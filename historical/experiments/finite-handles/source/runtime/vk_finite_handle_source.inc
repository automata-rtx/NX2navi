// The shadow evaluator reads the descriptors this draw actually packed, using original stage reflection.
// Refusal leaves the current command, descriptors and texture pools alone.
enum {
    FINITE_HANDLE_UBO, FINITE_HANDLE_SSBO,
};
typedef enum {
    FINITE_HANDLE_NO_SOURCE = 1,
    FINITE_HANDLE_BINDING_MISSING,
    FINITE_HANDLE_OUTSIDE,
    FINITE_HANDLE_UNORDERED,
    FINITE_HANDLE_LEASE_STALE,
    FINITE_HANDLE_NON_HOST,
    FINITE_HANDLE_NOT_FROZEN,
    FINITE_HANDLE_SCOPE_CHANGED,
} FiniteHandleSourceRefusal;

typedef struct {
    VkExec *ex;
    const VkPipeInfo *info;
    const VkDescSlot *packed;
    uint32_t count;
    unsigned stage;
    int nvn_stage;
    const prog_t *program;
    VkCommandBuffer command;
    VkPipeline pipeline;
    const EffectDeclaration *effect;
    RcRegistry *registry;
    RcRegistryPosition position;
    uint64_t authority, mapping, protection, topology;
    VkUsnapLease leases[18];   // one lease for each guest UBO slot
    unsigned snapshots;
    int raw;
    FiniteHandleSourceRefusal refusal;
} FiniteHandleSource;

static int finite_handle_source_begin(FiniteHandleSource *s, VkExec *ex, const VkPipeInfo *info,
                                      const VkDescSlot *packed, uint32_t count, unsigned stage) {
    *s = (FiniteHandleSource){0};
    if (!ex || !ex->dc || !ex->prog || !ex->cb || !info || !info->pool || !packed || count > MAX_DESC ||
        info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS ||
        (stage != GFX_STAGE_FS && stage != GFX_STAGE_VS) ||
        ex->dc->mo_ovr_on || ex->dc->sf_mvprev || ex->dc->mfb_stage || ex->tonemap_extent.width) return 0;
    const EffectDeclaration *effect = effect_for_program(ex);
    const RcRegistryPosition at = vk_exec_resource_position();
    RcRegistry *registry = rc_registry_runtime();
    uint64_t authority = rc_registry_authority_epoch(registry);
    if (!effect || !authority || !rc_registry_position_valid(at) || at.scene != ex->fence ||
        at.scene != effect->position.scene || !effect->position.ordinal ||
        at.ordinal != effect->position.ordinal - 1 || !ex->dc->B.pipe[0]) return 0;
    *s = (FiniteHandleSource){.ex = ex, .info = info, .packed = packed, .count = count, .stage = stage,
        .nvn_stage = nvn_stage_of(stage), .program = ex->prog, .command = ex->cb, .pipeline = ex->dc->B.pipe[0],
        .effect = effect, .registry = registry, .position = at, .authority = authority};
    return 1;
}

static int finite_handle_source_current(const FiniteHandleSource *s) {
    if (!s->ex || s->refusal || s->ex->cb != s->command || s->ex->prog != s->program ||
        s->ex->dc->B.pipe[0] != s->pipeline || effect_for_program(s->ex) != s->effect ||
        rc_registry_position_compare(vk_exec_resource_position(), s->position) ||
        rc_registry_authority_epoch(s->registry) != s->authority) return 0;
    if (s->raw && (s->mapping != mem_mapping_serial() || s->protection != mem_protection_serial() ||
                   s->topology != vk_native_effect_topology())) return 0;
    for (unsigned bits = s->snapshots; bits; bits &= bits - 1)
        if (!vk_usnap_lease_valid(&s->leases[__builtin_ctz(bits)])) return 0;
    return 1;
}

static int finite_handle_refuse(FiniteHandleSource *s, FiniteHandleSourceRefusal reason) {
    if (!s->refusal) s->refusal = reason;
    return 0;
}

static const VkPipeBinding *finite_handle_binding(const FiniteHandleSource *s, unsigned kind, unsigned set,
                                                  unsigned binding, VkDescriptorBufferInfo *selected) {
    const VkPipeBinding *found = NULL;
    uint32_t nd = 0;
    for (uint32_t i = 0; i < s->info->n_bindings; ++i) {
        const VkPipeBinding *b = &s->info->bindings[i];
        const uint32_t count = b->count ? b->count : 1;
        if (nd > s->count || count > s->count - nd) return NULL;
        if (b->stage == s->stage && b->kind == kind && b->res && b->res->set == set && b->res->binding == binding) {
            if (found || count != 1) return NULL;
            found = b;
            *selected = s->packed[nd].buffer;
        }
        nd += count;
    }
    return nd == s->count ? found : NULL;
}

static int finite_handle_ordered(const FiniteHandleSource *s, uint64_t address) {
    return address && address <= UINT64_MAX - 4 && vk_exec_effects_read_allowed(address, 4) &&
        rc_registry_read_range_at(s->registry, (RcSourceRange){1, address, 4}, s->position) == RC_REGISTRY_OK &&
        rc_registry_authority_epoch(s->registry) == s->authority;
}

static int finite_handle_snapshot(FiniteHandleSource *s, const p_bind_buf *original, unsigned slot,
                                  VkDescriptorBufferInfo selected, uint64_t offset, uint32_t *word) {
    if (!LIM.ubo_max || !original->addr || !original->size || original->addr > UINT64_MAX - offset) return 0;
    const uint64_t extent = original->size < LIM.ubo_max ? original->size : LIM.ubo_max;
    VkUsnapLease lease;
    VkDescriptorBufferInfo snapshot;
    if (!vk_usnap_find_lease(original->addr, extent, LIM.ubo_align, &snapshot, &lease) ||
        !pool_domain_same_buffer(selected, snapshot)) return 0;
    if (!finite_handle_ordered(s, original->addr + offset))
        return finite_handle_refuse(s, FINITE_HANDLE_UNORDERED);
    const uint8_t *bytes = vk_usnap_map();
    if (!bytes || !vk_usnap_lease_valid(&lease))
        return finite_handle_refuse(s, FINITE_HANDLE_LEASE_STALE);
    memcpy(word, bytes + snapshot.offset + offset, 4);
    if (!vk_usnap_lease_valid(&lease)) return finite_handle_refuse(s, FINITE_HANDLE_LEASE_STALE);
    s->leases[slot] = lease;
    s->snapshots |= 1u << slot;
    return 1;
}

static int finite_handle_scratch(FiniteHandleSource *s, VkRegularBufferRole role,
                                 VkDescriptorBufferInfo selected, uint64_t offset, uint32_t *word) {
    const DrawCtx *cx = s->ex->dc;
    const CbRes *owner = cx->res;
    if (!owner || owner->fence != s->position.scene || cx->regular_scope != s->ex ||
        rc_registry_position_compare(s->position, cx->regular_position)) return 0;
    const uint64_t owner_id = __atomic_load_n(&owner->regular_owner, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; owner_id && i < cx->regular_count; ++i) {
        const VkRegularBufferRead *read = &cx->regular_reads[i];
        if (read->role != role || read->native_owner != owner_id || read->storage_kind != REGULAR_STORAGE_SCRATCH ||
            (read->provider != REGULAR_BUFFER_RAW_CAPTURE && read->provider != REGULAR_BUFFER_PACKED_CAPTURE) ||
            rc_registry_position_compare(s->position, read->position) ||
            !pool_domain_same_buffer(read->descriptor, selected)) continue;
        const ScratchUse *storage = read->storage;
        if (storage && storage->map && storage->buffer == selected.buffer && selected.offset <= storage->size &&
            selected.range <= storage->size - selected.offset) {
            if (read->address > UINT64_MAX - offset || !finite_handle_ordered(s, read->address + offset))
                return finite_handle_refuse(s, FINITE_HANDLE_UNORDERED);
            memcpy(word, storage->map + selected.offset + offset, 4);
            return 1;
        }
    }
    return 0;
}

static int finite_handle_storage(FiniteHandleSource *s, const GfxShaderRes *r,
                                 VkDescriptorBufferInfo selected, uint64_t offset, uint32_t *word) {
    if (r->ptr || ubo_ptr_res(r)) return finite_handle_refuse(s, FINITE_HANDLE_NO_SOURCE);
    int ubo = 0;
    const int slot = ssbo_slot(r, s->nvn_stage, &ubo);
    if (slot < 0 || slot >= 16 || ubo) return finite_handle_refuse(s, FINITE_HANDLE_NO_SOURCE);
    const p_bind_buf *original = &s->ex->ssbo[s->nvn_stage][slot];
    const uint64_t alignment = vk_caps.sbuf_align;
    if (!original->addr || (alignment && (alignment & (alignment - 1))))
        return finite_handle_refuse(s, FINITE_HANDLE_NO_SOURCE);
    const uint64_t lead = alignment ? original->addr & (alignment - 1) : 0;
    const uint64_t base = original->addr - lead;
    if (!original->size || original->size > UINT64_MAX - lead || selected.range > original->size + lead ||
        selected.range > UINT64_MAX - base) return finite_handle_refuse(s, FINITE_HANDLE_OUTSIDE);

    // Looking up physical provenance must never allocate, choose or sync a different binding.
    const VkPoolImageBufferOrigin origin = vk_pool_image_buffer_origin(base, selected);
    if (strcmp(origin.kind, "raw-import")) return finite_handle_refuse(s, FINITE_HANDLE_NON_HOST);
    const uint64_t address = base + offset;
    if (!finite_handle_ordered(s, address)) return finite_handle_refuse(s, FINITE_HANDLE_UNORDERED);
    const uint64_t mapping = mem_mapping_serial(), protection = mem_protection_serial();
    if (!mapping || !protection || !origin.topology || !mem_read_hold(address, 4))
        return finite_handle_refuse(s, FINITE_HANDLE_NOT_FROZEN);
    int stable = mem_frozen_stable(address) && mem_frozen_stable(address + 3) &&
        mem_mapping_range_unchanged(address, 4, mapping) && mem_protection_range_unchanged(address, 4, protection);
    if (stable) memcpy(word, (const void *)(uintptr_t)address, 4);
    stable = stable && mapping == mem_mapping_serial() && protection == mem_protection_serial() &&
        origin.topology == vk_native_effect_topology();
    mem_read_release();
    if (!stable) return finite_handle_refuse(s, FINITE_HANDLE_NOT_FROZEN);
    if (!finite_handle_ordered(s, address)) return finite_handle_refuse(s, FINITE_HANDLE_UNORDERED);
    if (s->raw && (s->mapping != mapping || s->protection != protection || s->topology != origin.topology))
        return finite_handle_refuse(s, FINITE_HANDLE_SCOPE_CHANGED);
    s->raw = 1;
    s->mapping = mapping;
    s->protection = protection;
    s->topology = origin.topology;
    return 1;
}

static int finite_handle_source_word(void *context, unsigned kind, unsigned original_set, unsigned original_binding,
                                    uint64_t offset, uint32_t *word) {
    FiniteHandleSource *s = context;
    if (!s || !word) return 0;
    if (!finite_handle_source_current(s)) return finite_handle_refuse(s, FINITE_HANDLE_SCOPE_CHANGED);
    if (kind != FINITE_HANDLE_UBO && kind != FINITE_HANDLE_SSBO)
        return finite_handle_refuse(s, FINITE_HANDLE_NO_SOURCE);
    VkDescriptorBufferInfo selected = {0};
    const VkPipeBinding *b = finite_handle_binding(s, kind == FINITE_HANDLE_UBO ? GFX_RES_UBO : GFX_RES_SSBO,
                                                  original_set, original_binding, &selected);
    if (!b || !selected.buffer || selected.buffer == Z.zbuf ||
        (kind == FINITE_HANDLE_SSBO && (b->res->flags & 1)))
        return finite_handle_refuse(s, FINITE_HANDLE_BINDING_MISSING);
    if ((offset & 3) || selected.range == VK_WHOLE_SIZE || offset > selected.range ||
        4 > selected.range - offset || selected.offset > UINT64_MAX - offset - 4)
        return finite_handle_refuse(s, FINITE_HANDLE_OUTSIDE);

    EffectInputCapture *capture = effect_active_capture(s->ex, s->nvn_stage);
    if (capture && (capture->ex != s->ex || rc_registry_position_compare(capture->read_position, s->position)))
        capture = NULL;
    uint32_t value;
    if (kind == FINITE_HANDLE_UBO) {
        const int slot = b->res->slot;
        if (slot == 0 && selected.range == VK_C0_BYTES) {
            const DrawCtx *cx = s->ex->dc;
            const unsigned k = s->stage == GFX_STAGE_VS ? 0 : 1;
            const VkDescriptorBufferInfo generated = {cx->B.c0_buf[k], cx->B.c0_off[k], VK_C0_BYTES};
            const uint8_t *bytes = NULL;
            if (capture && capture->c0_ready && (capture->uniforms & 1) &&
                pool_domain_same_buffer(capture->uniform[0], selected)) bytes = capture->c0;
            else if (cx->B.c0_valid[k] && pool_domain_same_buffer(generated, selected)) bytes = cx->B.c0[k];
            if (!bytes) return finite_handle_refuse(s, FINITE_HANDLE_NO_SOURCE);
            memcpy(&value, bytes + offset, 4);
        } else {
            if (slot < 3 || slot - 3 >= 18) return finite_handle_refuse(s, FINITE_HANDLE_NO_SOURCE);
            if (!finite_handle_snapshot(s, &s->ex->ubo[s->nvn_stage][slot - 3], (unsigned)(slot - 3),
                                        selected, offset, &value) &&
                (s->refusal || !finite_handle_scratch(s, REGULAR_BUFFER_UBO, selected, offset, &value)))
                return finite_handle_refuse(s, FINITE_HANDLE_NO_SOURCE);
        }
    } else {
        const EffectStorageCapture *storage = capture ? effect_storage_find(capture, original_set, original_binding) : NULL;
        if (storage && storage->immutable && !storage->written && storage->bytes &&
            pool_domain_same_buffer(storage->descriptor, selected)) {
            if (storage->addr > UINT64_MAX - offset || !finite_handle_ordered(s, storage->addr + offset))
                return finite_handle_refuse(s, FINITE_HANDLE_UNORDERED);
            memcpy(&value, storage->bytes + offset, 4);
        } else if (!finite_handle_scratch(s, REGULAR_BUFFER_SSBO, selected, offset, &value) &&
                   (s->refusal || !finite_handle_storage(s, b->res, selected, offset, &value))) return 0;
    }
    if (!finite_handle_source_current(s)) return finite_handle_refuse(s, FINITE_HANDLE_SCOPE_CHANGED);
    *word = value;
    return 1;
}
