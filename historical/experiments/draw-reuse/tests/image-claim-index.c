
static SharedImageClaim *take_mapped(RcInterval interval, RcRegistryPosition position) {
    EffectClaim claim = {.effect = interval};
    RcRegistryWriteExtent extent;
    RcRegistryWrite ticket;
    assert(shared_image_take_mapped(&claim, &extent, &ticket, position) == RC_REGISTRY_OK);
    return claim.shared;
}

static void cancel_claim(SharedImageClaim *claim, RcRegistryPosition output) {
    assert(rc_registry_image_producer_resolve(registry, claim->ticket, output, NULL, 1) == RC_REGISTRY_OK);
    shared_image_release(claim, NULL, output, 0, 0);
}

static uint32_t unresolved(RcRegistryWrite ticket, RcRegistryPosition output) {
    RcRegistryImageProducerState state;
    assert(rc_registry_image_producer_state(registry, ticket, output, &state));
    return state.unresolved;
}

int main(void) {
    registry = rc_registry_create((RcRegistryConfig){256, 128, 16});
    assert(registry);
    const RcRegistryPosition early = {1, 3}, later = {1, 5}, next_scene = {2, 3};
    const RcInterval a = {0x1000, 11, {2, 0x1000, 64}};
    RcInterval b = a;
    do {
        b.address += 64;
        b.range.offset += 64;
    } while (shared_image_bucket(a, early.scene) != shared_image_bucket(b, early.scene));
    RcInterval remapped = a;
    remapped.mapping++;

    assert(rc_registry_declare_through(registry, (RcRegistryPosition){1, 2}) == RC_REGISTRY_OK);
    EffectClaim duplicate = {.effect = a}, first = {.next = &duplicate, .effect = a};
    RcRegistryWriteExtent extents[2];
    RcRegistryWrite tickets[2];
    assert(shared_image_take_mapped(&first, extents, tickets, early) == RC_REGISTRY_OK);
    assert(first.shared == duplicate.shared && first.shared->refs == 2);
    SharedImageClaim *collision = take_mapped(b, early);
    SharedImageClaim *mapped_elsewhere = take_mapped(remapped, early);
    assert(first.shared != collision && first.shared != mapped_elsewhere && collision != mapped_elsewhere);
    assert(unresolved(first.shared->ticket, early) == 2);
    assert(rc_registry_declare_through(registry, (RcRegistryPosition){1, 4}) == RC_REGISTRY_OK);

    SharedImageClaim *delayed = take_mapped(a, later);
    assert(delayed == first.shared && delayed->refs == 3);
    assert(unresolved(delayed->ticket, later) == 1);
    cancel_claim(first.shared, early);
    assert(unresolved(delayed->ticket, early) == 1 && unresolved(delayed->ticket, later) == 1);
    cancel_claim(duplicate.shared, early);
    assert(unresolved(delayed->ticket, early) == 0 && unresolved(delayed->ticket, later) == 1);

    assert(rc_registry_declare_through(registry, (RcRegistryPosition){2, 2}) == RC_REGISTRY_OK);
    SharedImageClaim *new_scene = take_mapped(a, next_scene);
    assert(new_scene != delayed && new_scene->ticket.id != delayed->ticket.id);
    cancel_claim(collision, early);
    assert(shared_image_find(*shared_image_bucket(a, early.scene), a, early.scene) == delayed);
    cancel_claim(mapped_elsewhere, early);
    cancel_claim(new_scene, next_scene);
    cancel_claim(delayed, later);

    const RcSourceRange legacy = {RC_GUEST_COMPATIBILITY_BACKING, 0x5000, 64};
    const RcRegistryPosition legacy_output = {2, 5};
    SharedImageClaim *legacy_a = shared_image_take(legacy, legacy_output);
    SharedImageClaim *legacy_b = shared_image_take(legacy, legacy_output);
    assert(legacy_a == legacy_b && unresolved(legacy_a->ticket, legacy_output) == 2);
    cancel_claim(legacy_a, legacy_output);
    cancel_claim(legacy_b, legacy_output);

    for (unsigned i = 0; i < SHARED_IMAGE_BUCKETS; ++i) assert(!shared_images[i]);
    assert(image_requests == 2 && image_unique == 1);
    assert(mapped_image_requests == 6 && mapped_image_unique == 4);
    assert(!rc_registry_stats(registry).writers);
    rc_registry_destroy(registry);
    puts("Shared image claims preserve colliding keys, mapping and scene identities, and each producer position.");
    (void)cpu_results_transferred;
}
