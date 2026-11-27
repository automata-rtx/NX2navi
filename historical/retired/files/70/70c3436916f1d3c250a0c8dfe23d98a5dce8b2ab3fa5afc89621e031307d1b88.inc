
// The exact word is provenance for an unchanged descriptor. Its capture owner retains both native buffers.
typedef struct {
    VkBuffer mirror, import;
    RcRegistryBufferSpan native;
    uint64_t descriptor_size;
    RcRegistryPosition read;
} SelectedMirrorWord;

static RcRegistryResult selected_mirror_word_locked(const VkMemSpanCapture *capture, const VkMemSpan *selected,
    uint64_t word, uint64_t descriptor_size, RcRegistryPosition read, SelectedMirrorWord *out) {
    if (!capture->host || !capture->native_input || !capture->mirror_incarnation || descriptor_size < 4 ||
        descriptor_size > capture->size || descriptor_size > selected->avail || (word & 3) || word > UINT64_MAX - 4 ||
        word < capture->address || word - capture->address > descriptor_size - 4 ||
        nvn_gpu_only(word)) return RC_REGISTRY_UNSUPPORTED;
    const PoolRec *pool = capture->provider;
    if (!span_capture_match(capture, selected)) return RC_REGISTRY_STALE;
    if (!pool || pool != capture->window || pool->kind != POOL_IMPORT || pool->smap ||
        !pool->gpa_host_coherent || !pool->buf || pool->buf == selected->buffer || !pool->publication ||
        pool->acc_sub != msub)
        return RC_REGISTRY_UNSUPPORTED;
    const uint64_t delta = word - capture->address;
    if (delta > UINT64_MAX - selected->offset || selected->offset + delta > UINT64_MAX - 4 ||
        ((selected->offset + delta) & 3))
        return RC_REGISTRY_INVALID;

    uint32_t count;
    const RcInterval *mapping = mem_backing_intervals(capture->host, &count);
    for (uint32_t i = 0; i < count; ++i) {
        const RcInterval part = mapping[i];
        if (word < part.address || word - part.address >= part.range.size) continue;
        const uint64_t local = word - part.address;
        if (!part.mapping || part.range.backing == RC_GUEST_COMPATIBILITY_BACKING ||
            part.range.size - local < 4 || local > UINT64_MAX - part.range.offset ||
            part.range.offset + local > UINT64_MAX - 4 || ((part.range.offset + local) & 3))
            return RC_REGISTRY_UNSUPPORTED;
        *out = (SelectedMirrorWord){.mirror = selected->buffer, .import = pool->buf,
            .native = {{word, part.mapping, {part.range.backing, part.range.offset + local, 4}},
                       {pool->publication, capture->mirror_incarnation, selected->offset + delta}},
            .descriptor_size = descriptor_size, .read = read};
        return RC_REGISTRY_OK;
    }
    return RC_REGISTRY_UNSUPPORTED;
}

static RcRegistryResult selected_mirror_word(const VkMemSpanCapture *capture, const VkMemSpan *selected,
    uint64_t word, uint64_t descriptor_size, RcRegistryPosition read, SelectedMirrorWord *out) {
    if (!out) return RC_REGISTRY_INVALID;
    *out = (SelectedMirrorWord){0};
    if (!capture || !selected || !rc_registry_position_valid(read)) return RC_REGISTRY_INVALID;
    if (vk_exec_shared() || rc_registry_position_compare(read, vk_exec_resource_position()) ||
        !rc_registry_provisional_read_current(rc_registry_runtime(), read)) return RC_REGISTRY_STALE;
    plat_mutex_lock_shared(&pool_lock);
    RcRegistryResult result = selected_mirror_word_locked(capture, selected, word, descriptor_size, read, out);
    plat_mutex_unlock_shared(&pool_lock);
    return result;
}

