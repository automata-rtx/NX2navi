// The two cuts below are diagnostic targets attested to exact final module SHA-256. All renderer choices are complete
// before this observer inspects the packed descriptors. Use the selected arena or a verified raw import, never a twin.
typedef struct {
    const char *sha;
    uint8_t storage, control[3];
    uint16_t offset[3];
} PoolImageDomainProbe;

static const PoolImageDomainProbe pool_domain_probes[] = {
    {"ea2de0072ebb960d56afdcc6f42ea4d80654464520ad128331257c004d0605ba", 15, {22,20,21}, {1312,132,748}},
    {"3df368ecf7262d9fd0f0ae2de20baba97605ab672663e517254235e84d702696", 18, {26,24,25}, {1344,132,748}},
};
static const char *pool_domain_order_name(RcRegistryResult result) {
    if (result == RC_REGISTRY_OK) return "open";
    if (result == RC_REGISTRY_BLOCKED) return "blocked";
    return "unclassified";
}

typedef struct {
    VkDescriptorBufferInfo descriptor;
    VkPoolImageBufferOrigin origin;
    VkUsnapLease lease;
    uint64_t requested, address, declared, version, mapping, protection, authority;
    unsigned kind, slot, offset;
    const char *result, *order, *overlap, *address_mode;
    uint32_t word;
    uint8_t available;
} PoolImageDomainSource;

typedef struct {
    const VkExec *owner;
    const PoolImageDomainProbe *probe;
    RcRegistryPosition position;
    int64_t world_us;
    uint64_t frame, pool_generation, set_sampler_generation;
    VkPipeline pipeline;
    VkDescriptorSet image_set;
    VkImage image;
    VkImageView view;
    uint32_t pool_index, cell, storage_byte, window;
    const GfxShaderRes *storage_resource;
    p_bind_buf resolved_storage;
    VkDescriptorBufferInfo resolved_descriptor;
    PoolImageDomainSource sources[5];
    const char *result;
} PoolImageDomainObservation;

static _Thread_local PoolImageDomainObservation pool_domain_observation;
static uint32_t pool_domain_reports[8][2]; // Startup and six 5-second windows plus the final bucket.

static int pool_domain_same_buffer(VkDescriptorBufferInfo a, VkDescriptorBufferInfo b) {
    return a.buffer == b.buffer && a.offset == b.offset && a.range == b.range;
}

static void pool_domain_note_storage(VkExec *ex, const GfxShaderRes *resource,
                                     const p_bind_buf *original, VkDescriptorBufferInfo selected) {
    PoolImageDomainObservation *o = &pool_domain_observation;
    if (o->owner != ex || o->storage_resource != resource ||
        rc_registry_position_compare(o->position, vk_exec_resource_position())) return;
    o->resolved_storage = *original;
    o->resolved_descriptor = selected;
}

static void pool_domain_word(PoolImageDomainObservation *o, PoolImageDomainSource *source,
                             VkExec *ex, const VkPipeBinding *binding,
                             const VkDescSlot *descriptor, uint32_t offset, int storage) {
    const GfxShaderRes *resource = binding ? binding->res : NULL;
    source->result = "descriptor-missing";
    source->order = source->overlap = "unknown";
    source->origin.kind = "no-origin";
    if (!resource || !descriptor) return;
    source->descriptor = descriptor->buffer;
    source->kind = binding->kind;
    if ((storage && (binding->kind != GFX_RES_SSBO || (resource->flags & 1))) ||
            (!storage && binding->kind != GFX_RES_UBO)) {
        source->result = "descriptor-type";
        return;
    }
    if (descriptor->buffer.buffer == Z.zbuf || !descriptor->buffer.buffer) {
        source->result = "zero-or-missing";
        return;
    }
    if (binding->count > 1) {
        source->result = "outside-descriptor";
        return;
    }

    source->offset = offset;
    int word_in_range = offset != UINT32_MAX && offset <= descriptor->buffer.range &&
        4 <= descriptor->buffer.range - offset;
    const p_bind_buf *original = NULL;
    int slot = -1, ubo = 0;
    if (storage) {
        slot = ssbo_slot(resource, NVN_STAGE_FS, &ubo);
        source->address_mode = resource->ptr ? "pointer-table" : ubo_ptr_res(resource) ? "uniform-pointer" :
            slot >= 0 ? (ubo ? "uniform-slot" : "storage-slot") : "special";
        if (o->storage_resource == resource &&
            pool_domain_same_buffer(o->resolved_descriptor, descriptor->buffer)) original = &o->resolved_storage;
        else if (!resource->ptr && slot >= 0 && slot < 16)
            original = ubo ? &ex->ubo[NVN_STAGE_FS][slot] : &ex->ssbo[NVN_STAGE_FS][slot];
        EffectInputCapture *capture = effect_active_capture(ex, NVN_STAGE_FS);
        EffectStorageCapture *entry = capture ? effect_storage_find(capture, resource->set, resource->binding) : NULL;
        if (entry && entry->immutable && entry->bytes &&
                pool_domain_same_buffer(entry->descriptor, descriptor->buffer)) {
            source->requested = original ? original->addr : 0;
            source->declared = original ? original->size : 0;
            source->address = entry->addr;
            source->result = "selected-effect-snapshot";
            // This is the selected immutable allocation at this operation. Its original content version is not exposed.
            if (word_in_range) {
                memcpy(&source->word, entry->bytes + offset, 4);
                source->available = 1;
            }
            return;
        }
    } else {
        slot = resource->slot;
        source->address_mode = "uniform-slot";
        if (slot == 0 && word_in_range && descriptor->buffer.range == VK_C0_BYTES) {
            const DrawCtx *cx = ex->dc;
            const unsigned fragment = 1;
            const uint8_t *bytes = NULL;
            const EffectInputCapture *capture = effect_active_capture(ex, NVN_STAGE_FS);
            VkDescriptorBufferInfo generated = {cx->B.c0_buf[fragment], cx->B.c0_off[fragment], VK_C0_BYTES};
            if (capture && capture->c0_ready && (capture->uniforms & 1) &&
                    pool_domain_same_buffer(capture->uniform[0], descriptor->buffer))
                bytes = capture->c0;
            else if (cx->B.c0_valid[fragment] && pool_domain_same_buffer(generated, descriptor->buffer))
                bytes = cx->B.c0[fragment];
            if (bytes) {
                memcpy(&source->word, bytes + offset, sizeof source->word);
                source->address_mode = "generated-bank";
                source->result = "selected-generated-c0";
                source->available = 1;
                return;
            }
        }
        if (slot >= 3 && slot - 3 < 18) {
            ubo = 1;
            original = &ex->ubo[NVN_STAGE_FS][slot - 3];
        }
    }

    if (!original || !original->addr) {
        source->result = "indirect-or-special-origin";
        return;
    }
    if (slot >= 0) source->slot = (unsigned)slot;
    source->requested = original->addr;
    source->declared = original->size;
    uint64_t lead = storage && vk_caps.sbuf_align ? original->addr & (vk_caps.sbuf_align - 1) : 0;
    source->address = original->addr - lead;
    source->origin = vk_pool_image_buffer_origin(source->address, descriptor->buffer);
    source->result = source->origin.kind;
    if (storage && descriptor->buffer.range && descriptor->buffer.range != VK_WHOLE_SIZE &&
        descriptor->buffer.range <= UINT64_MAX - source->address) {
        RcSourceRange whole = {1, source->address, descriptor->buffer.range};
        source->overlap = pool_domain_order_name(rc_registry_read_range_at(rc_registry_runtime(), whole,
                                                                           vk_exec_resource_position()));
    }
    if (!word_in_range || offset > UINT64_MAX - source->address || source->address + offset > UINT64_MAX - 4) {
        if (offset != UINT32_MAX) source->result = "outside-descriptor";
        return;
    }
    uint64_t address = source->address + offset;
    RcRegistry *registry = rc_registry_runtime();
    RcRegistryPosition position = vk_exec_resource_position();
    RcSourceRange range = {1, address, 4};
    RcRegistryResult ordered = rc_registry_read_range_at(registry, range, position);
    source->order = pool_domain_order_name(ordered);

    if (!storage && ubo && original->size) {
        VkUsnapLease lease;
        VkDescriptorBufferInfo snap;
        uint64_t extent = original->size < LIM.ubo_max ? original->size : LIM.ubo_max;
        if (vk_usnap_find_lease(original->addr, extent, LIM.ubo_align, &snap, &lease) &&
                pool_domain_same_buffer(snap, descriptor->buffer) && vk_usnap_map() &&
                vk_usnap_lease_valid(&lease)) {
            memcpy(&source->word, vk_usnap_map() + snap.offset + offset, 4);
            if (!vk_usnap_lease_valid(&lease)) {
                source->result = "uniform-lease-changed";
                return;
            }
            source->lease = lease;
            source->version = lease.capture;
            source->result = "selected-uniform-snapshot";
            source->available = 1;
            return;
        }
    }

    if (strcmp(source->origin.kind, "raw-import")) return;
    if (ordered != RC_REGISTRY_OK || !vk_exec_effects_read_allowed(address, 4)) {
        source->result = "earlier-or-overlapping-authority";
        return;
    }
    // The observer cannot make read-only pages or establish a new captured input. Trust only a pre-existing freeze.
    source->mapping = mem_mapping_serial();
    source->protection = mem_protection_serial();
    if (!source->mapping || !source->protection || !mem_read_hold(address, 4)) {
        source->result = "host-hold-unavailable";
        return;
    }
    source->authority = rc_registry_authority_epoch(registry);
    int stable = source->authority && mem_frozen_stable(address) && mem_frozen_stable(address + 3) &&
        mem_mapping_range_unchanged(address, 4, source->mapping) &&
        mem_protection_range_unchanged(address, 4, source->protection);
    if (stable) {
        memcpy(&source->word, (const void *)(uintptr_t)address, 4);
        stable = source->authority == rc_registry_authority_epoch(registry) &&
            source->origin.topology == vk_native_effect_topology() &&
            mem_mapping_range_unchanged(address, 4, source->mapping) &&
            mem_protection_range_unchanged(address, 4, source->protection);
    }
    mem_read_release();
    if (stable) stable = rc_registry_read_range_at(registry, range, position) == RC_REGISTRY_OK;
    source->result = stable ? "frozen-raw-word" : "raw-bytes-unproven";
    source->available = stable != 0;
}

static void pool_domain_begin(VkExec *ex, const VkPipeInfo *info) {
    if (!vk_pool_image_domain_observer_on()) return;
    PoolImageDomainObservation *o = &pool_domain_observation;
    o->owner = NULL;
    if (!info->pool || info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS || info->n_sets != 2) return;
    VkPipeline pipeline = ex->dc->B.pipe[0];
    SamplerPoolModuleObservation module = sampler_pool_observer_pipeline_module(pipeline);
    if (!module.bytes || module.stage != VK_SHADER_STAGE_FRAGMENT_BIT) return;
    char digest[65];
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 32; i++) {
        digest[2*i] = hex[module.digest[i] >> 4];
        digest[2*i+1] = hex[module.digest[i] & 15];
    }
    digest[64] = 0;
    unsigned probe = 0;
    while (probe < sizeof pool_domain_probes / sizeof pool_domain_probes[0] &&
           strcmp(digest, pool_domain_probes[probe].sha)) probe++;
    if (probe == sizeof pool_domain_probes / sizeof pool_domain_probes[0]) return;
    int64_t world = frame_step_world_us();
    unsigned window = world < 0 ? 0 : world >= 30000000 ? 7 : (unsigned)(world / 5000000) + 1;
    if (__atomic_load_n(&pool_domain_reports[window][probe], __ATOMIC_RELAXED) >= 2) return;
    RcRegistryPosition position = vk_exec_resource_position();
    if (!rc_registry_position_valid(position)) return;
    *o = (PoolImageDomainObservation){.owner=ex, .probe=&pool_domain_probes[probe], .position=position,
        .world_us=world, .frame=__atomic_load_n(&gfx_counters.frames,__ATOMIC_RELAXED),
        .pipeline=pipeline, .window=window, .result="missing-control"};
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *b = &info->bindings[i];
        if (b->stage == GFX_STAGE_FS && b->set == 1 && b->binding == o->probe->storage &&
            b->kind == GFX_RES_SSBO && !(b->res->flags & 1)) {
            o->storage_resource = b->res;
            break;
        }
    }
}

static void pool_domain_prepare(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *packed, uint32_t count) {
    PoolImageDomainObservation *o = &pool_domain_observation;
    if (o->owner != ex || rc_registry_position_compare(o->position, vk_exec_resource_position())) return;
    const VkPipeBinding *bindings[4] = {0};
    const VkDescSlot *native[4] = {0};
    for (uint32_t i = 0, j = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *b = &info->bindings[i];
        uint32_t n = b->count ? b->count : 1;
        if (j > count || n > count-j) { o->result = "pack-layout"; return; }
        if (b->stage == GFX_STAGE_FS && b->set == 1) {
            if (b->binding == o->probe->storage) bindings[0] = b, native[0] = packed + j;
            for (unsigned u = 0; u < 3; u++)
                if (b->binding == o->probe->control[u]) bindings[u+1] = b, native[u+1] = packed + j;
        }
        j += n;
    }
    int controls = 1;
    for (unsigned u = 0; u < 3; u++) {
        pool_domain_word(o, &o->sources[u+1], ex, bindings[u+1], native[u+1], o->probe->offset[u], 0);
        controls &= o->sources[u+1].available;
    }
    if (controls) {
        // SPIR-V uses uint32 modular arithmetic. This is the image word address for a single, uniform-only site.
        uint32_t u0 = o->sources[1].word, u1 = o->sources[2].word, u2 = o->sources[3].word;
        uint32_t displacement = u1 >> 30 == 2 ? (((u1 & UINT32_C(0xfffff)) + u2) << 5) + 16 : 16;
        o->storage_byte = ((u0 + displacement - (u0 & UINT32_C(0xfffffff0))) >> 2) * 4;
    }
    // Even if a uniform's value is unknown, join the selected storage descriptor and classify its origin.
    pool_domain_word(o, &o->sources[0], ex, bindings[0], native[0], controls ? o->storage_byte : UINT32_MAX, 1);
    if (!controls) return;
    if (o->storage_byte <= UINT32_MAX - 4)
        pool_domain_word(o, &o->sources[4], ex, bindings[0], native[0], o->storage_byte + 4, 1);
    o->result = o->sources[0].result;
    if (!o->sources[0].available) return;
    uint32_t image = o->sources[0].word & UINT32_C(0xfffff);
    o->cell = image >= VK_POOL_TEX ? VK_POOL_TEX - 1 : image;
    o->result = "possible-scalar-cell";
}


static void pool_domain_bind_set(const VkExec *ex, unsigned index, VkDescriptorSet set) {
    if (!vk_pool_image_domain_observer_on()) return;
    PoolImageDomainObservation *o = &pool_domain_observation;
    if (o->owner != ex || rc_registry_position_compare(o->position, vk_exec_resource_position())) return;
    o->image_set = set;
    o->pool_index = index;
    o->pool_generation = PL.completed_generation;
    o->set_sampler_generation = sampler_sets[index].lease.generation;
    if (strcmp(o->result, "possible-scalar-cell")) return;
    if (PL.cur != (int)index || PL.set_rebuild[index] || PL.set_synced[index] != PL.logn) {
        o->result = "set-projection-unknown";
        return;
    }
    uint32_t entry = 2 * VK_POOL_TEX + o->cell;  // exact final modules use native sampled-image binding 2
    o->image = PL.image[entry];
    o->view = PL.view[entry];
    if (!o->view) o->result = "set-view-absent";
    else if (!o->image) o->result = "set-stand-in";
}

static int pool_domain_source_still_bound(const PoolImageDomainSource *s) {
    if (!s->available) return 1;
    if (s->lease.capture) return vk_usnap_lease_valid(&s->lease);
    if (!s->authority) return 1;  // exact effect-owned immutable command scratch
    uint64_t address = s->address + s->offset;
    return s->origin.topology == vk_native_effect_topology() &&
        s->authority == rc_registry_authority_epoch(rc_registry_runtime()) &&
        mem_mapping_range_unchanged(address, 4, s->mapping) &&
        mem_protection_range_unchanged(address, 4, s->protection);
}

static void pool_domain_issued(const VkExec *ex) {
    if (!vk_pool_image_domain_observer_on()) return;
    PoolImageDomainObservation *o = &pool_domain_observation;
    if (o->owner != ex || !o->image_set || o->pipeline != ex->dc->B.pipe[0] ||
         rc_registry_position_compare(o->position, vk_exec_resource_position())) return;
    o->owner = NULL;
    unsigned probe = (unsigned)(o->probe - pool_domain_probes);
    if (__atomic_fetch_add(&pool_domain_reports[o->window][probe], 1, __ATOMIC_RELAXED) >= 2) return;
    if (!strcmp(o->result, "possible-scalar-cell") || !strcmp(o->result, "set-stand-in")) {
        for (unsigned i = 0; i < 5; i++) {
            if (pool_domain_source_still_bound(&o->sources[i])) continue;
            o->result = "source-changed-before-issue";
            break;
        }
        plat_mutex_lock(&pool_mt);
        if (o->pool_generation != PL.completed_generation || o->image_set != PL.sets[o->pool_index] ||
            o->set_sampler_generation != sampler_sets[o->pool_index].lease.generation)
            o->result = "set-changed-before-issue";
        plat_mutex_unlock(&pool_mt);
    }
    rt_log("resource-core pool-image-domain issued sha=%s world_us=%lld frame=%llu scene=%llu ordinal=%llu prog=%llu "
           "binding=%u native_set=%p set_index=%u generation=%llu sampler_generation=%llu result=%s "
           "storage_byte=%u image_cell=%u image=%p view=%p",
        o->probe->sha, (long long)o->world_us, (unsigned long long)o->frame, (unsigned long long)o->position.scene,
        (unsigned long long)o->position.ordinal, (unsigned long long)(ex->prog ? ex->prog->serial : 0),
        o->probe->storage, (void *)o->image_set, o->pool_index, (unsigned long long)o->pool_generation,
        (unsigned long long)o->set_sampler_generation, o->result, o->storage_byte, o->cell,
        (void *)o->image, (void *)o->view);
    for (unsigned i = 0; i < 5; i++) {
        const PoolImageDomainSource *s = &o->sources[i];
        rt_log("resource-core pool-image-domain input scene=%llu ordinal=%llu role=%u set=1 binding=%u slot=%u "
               "native=%p offset=%llu range=%llu request=%#llx address=%#llx declared=%llu backing=%s "
               "pool=%p pool_base=%#llx backing_offset=%llu topology=%llu mapping=%llu protection=%llu authority=%llu "
               "version=%llu address_mode=%s offset_word=%u available=%u word=%#x order=%s envelope=%s result=%s",
            (unsigned long long)o->position.scene, (unsigned long long)o->position.ordinal, i,
            i && i < 4 ? o->probe->control[i-1] : o->probe->storage, s->slot, (void *)s->descriptor.buffer,
            (unsigned long long)s->descriptor.offset, (unsigned long long)s->descriptor.range,
            (unsigned long long)s->requested, (unsigned long long)s->address, (unsigned long long)s->declared,
            s->origin.kind ? s->origin.kind : "no-origin", (void *)s->origin.origin, (unsigned long long)s->origin.pool_base,
            (unsigned long long)s->origin.backing_offset, (unsigned long long)s->origin.topology,
            (unsigned long long)s->mapping, (unsigned long long)s->protection, (unsigned long long)s->authority,
            (unsigned long long)s->version, s->address_mode ? s->address_mode : "unknown",
            s->offset, s->available, s->available ? s->word : 0,
            s->order ? s->order : "unknown", s->overlap ? s->overlap : "unknown",
            s->result ? s->result : "no-descriptor");
    }
}
