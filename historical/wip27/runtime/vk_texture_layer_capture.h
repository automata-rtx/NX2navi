// The read's ordered permission and memory cutoff apply to the complete original array. Only dirty stripes
// acquire storage. A page spanning two layers can conservatively mark both, so compare copied bytes before
// replacing either stripe or issuing conversion work.
static TextureLayerSource *texture_layer_capture(const VkCpuSampleRead *read, const TextureLayerPlan *plan,
                                                 MaterialSource *previous, TextureSourceObservation *delta,
                                                 const TextureSourceAuthority *authority, uint8_t digest[32]) {
    const TextureLayerSource *prior = previous ? previous->stripes : NULL;
    if (prior && (prior->count != plan->count || prior->layers_per_stripe != plan->layers_per_stripe))
        return NULL;
    if (prior) {
        if (previous->restore_readers == UINT32_MAX) rt_fatal("vk: array source reader limit");
        previous->restore_readers++;
    }
    RcBudgetTicket manifest_budget = {0};
    size_t manifest_size = sizeof(TextureLayerSource) + plan->count * sizeof(TextureLayerStripe *);
    TextureLayerSource *source = texture_layer_alloc(manifest_size, &manifest_budget);
    if (!source) goto done;
    memset(source, 0, manifest_size);
    source->budget = manifest_budget;
    source->count = plan->count;
    source->layers_per_stripe = plan->layers_per_stripe;
    RcRegistry *registry = rc_registry_runtime();
    for (uint32_t i = 0; i < plan->count; i++) {
        if (prior && !texture_source_span_dirty(delta, i)) {
            source->stripes[i] = texture_layer_stripe_acquire(prior->stripes[i]);
            continue;
        }
        TextureSourceSpan span = texture_layer_span(plan, i);
        RcBudgetTicket budget = {0};
        TextureLayerStripe *stripe = texture_layer_alloc(sizeof *stripe + (size_t)span.size, &budget);
        if (!stripe) goto discard;
        *stripe = (TextureLayerStripe){.span = span, .budget = budget, .refs = 1};
        source->stripes[i] = stripe;
        RcSourceRange range = {1, read->address + span.offset, span.size};
        RcRegistryReadObservation permission;
        if (rc_registry_source_acquire(registry, read->serial, range, &stripe->registration) != RC_REGISTRY_OK ||
            rc_registry_observe_at(registry, stripe->registration.handle, read->scope, read->position,
                                   &permission) != RC_REGISTRY_OK) goto discard;
        stripe->authority = (RcRegistryObservation){.handle = permission.handle, .range = permission.range,
            .guard = permission.guard, .content_revision = permission.content_revision};
    }
    if (!mem_read_hold(read->address, read->size)) goto discard;
    int current = mem_mapping_range_unchanged(read->address, read->size, read->mapping) &&
        mem_protection_range_unchanged(read->address, read->size, read->protection);
    if (current) {
        const uint8_t *guest = (const uint8_t *)(uintptr_t)read->address;
        for (uint32_t i = 0; i < plan->count; i++) {
            TextureLayerStripe *stripe = source->stripes[i];
            if (!prior || stripe != prior->stripes[i]) {
                memcpy(stripe->data, guest + stripe->span.offset, (size_t)stripe->span.size);
                source->captured_bytes += stripe->span.size;
            }
        }
    }
    mem_read_release();
    if (!current || !cpu_sample_read_permitted(read, &authority->ordered)) goto discard;
    memset(delta->dirty, 0, sizeof delta->dirty);
    blake3_hasher combined;
    blake3_hasher_init(&combined);
    for (uint32_t i = 0; i < plan->count; i++) {
        TextureLayerStripe *stripe = source->stripes[i];
        TextureLayerStripe *old = prior ? prior->stripes[i] : NULL;
        if (stripe != old) {
            if (old && old->registration.handle.id == stripe->registration.handle.id &&
                !memcmp(stripe->data, old->data, (size_t)stripe->span.size)) {
                // The new read proved the same bytes under the newer certificate of the same range lease.
                old->authority = stripe->authority;
                texture_layer_stripe_release(stripe);
                stripe = source->stripes[i] = texture_layer_stripe_acquire(old);
            } else {
                blake3_hasher hash;
                blake3_hasher_init(&hash);
                blake3_hasher_update(&hash, stripe->data, (size_t)stripe->span.size);
                blake3_hasher_finalize(&hash, stripe->digest, sizeof stripe->digest);
                delta->dirty[i >> 6] |= UINT64_C(1) << (i & 63);
            }
        }
        blake3_hasher_update(&combined, stripe->digest, sizeof stripe->digest);
    }
    blake3_hasher_finalize(&combined, digest, 32);
    goto done;

discard:
    texture_layer_source_free(source);
    source = NULL;
done:
    if (prior) previous->restore_readers--;
    return source;
}

static int cpu_sample_layer_upload(Tex **selected, Tex *frozen, VkCpuSampleRead *read,
                                  const TextureSourceObservation *observation, const TextureSourceAuthority *authority,
                                  const TextureLayerPlan *plan, MaterialSource *previous) {
    Tex *entry = *selected;
    TextureSourceObservation delta = *observation;
    uint8_t digest[32];
    TextureLayerSource *source = texture_layer_capture(read, plan, previous, &delta, authority, digest);
    if (!source) return 0;
    if (!cpu_sample_read_permitted(read, &authority->ordered)) goto discard;
    const uint64_t no_dirty[TEXTURE_SOURCE_MASK_WORDS] = {0};
    if (previous && !memcmp(delta.dirty, no_dirty, sizeof no_dirty) && entry->uploaded &&
        entry->material->resident.image == entry->pub.image) {
        if (rc_registry_read_commit(rc_registry_runtime(), &authority->ordered, &entry->material->input,
                                   &read->version) != RC_REGISTRY_OK) goto discard;
        source_commit(entry, &observation->stamp, 1);
        entry->material_version = read->version;
        read->material_path = 0;
        texture_layer_source_free(source);
        return cpu_sample_uploaded(entry, read);
    }
    if (!cpu_sample_commit_capture(read, authority)) goto discard;
    entry->source_layers = source;
    entry->source_layer_delta = previous && previous->stripes ? &delta : NULL;
    entry->source_copy_size = read->size;
    entry->source_copy_stamp = observation->stamp;
    entry->source_copy_authority = *authority;
    entry->source_copy_version = read->version;
    memcpy(entry->source_digest, digest, sizeof digest);
    entry->source_digest_valid = 1;
    VkConversionRefusal refusal = {.result = VK_NOT_READY};
    int replace = entry->uploaded && !entry->material;
    if (!replace || (entry->alloc && cpu_sample_replace_raw(entry, &refusal))) {
        entry->source_digest_valid = 1;
        upload_mode(entry, NULL, 0, observation, &refusal);
        if (cpu_sample_uploaded(entry, read)) return 1;
    }
    if (!content_source_present(entry) || refusal.result == VK_SUCCESS)
        cpu_sample_conversion_failed(read, VK_ERROR_OUT_OF_HOST_MEMORY, "exact array material publication failed");
    return cpu_sample_retry_upload(selected, frozen, read, observation, &refusal);

discard:
    texture_layer_source_free(source);
    return 0;
}
