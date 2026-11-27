static int regular_ssbo_candidate(const VkExec *ex, const VkPipeBinding *binding) {
    const GfxShaderRes *res = binding->res;
    if (binding->kind != GFX_RES_SSBO || !res || (res->flags & 1) || res->ptr ||
        binding->count > 1) return 0;
    int stage = nvn_stage_of(binding->stage), ubo = 0;
    int slot = ssbo_slot(res, stage, &ubo);
    if (stage == NVN_STAGE_CS || ubo || slot < 0 || slot >= 16) return 0;
    const p_bind_buf *bound = &ex->ssbo[stage][slot];
    return bound->addr && bound->size && bound->size <= REGULAR_RAW_LIMIT;
}

static int regular_descriptor_candidates(const VkExec *ex, const VkPipeInfo *info) {
    for (uint32_t i = 0; i < info->n_bindings; i++) {
        const VkPipeBinding *binding = &info->bindings[i];
        if (regular_ssbo_candidate(ex, binding)) return 1;
        if (binding->kind != GFX_RES_UBO) continue;
        int st = nvn_stage_of(binding->stage), first = binding->res->slot;
        for (int k = 0; k < (binding->count ? binding->count : 1); k++) {
            int slot = first + k - 3;
            if (slot < 0 || slot >= 18) continue;
            const p_bind_buf *bound = &ex->ubo[st][slot];
            if (bound->addr && bound->size && (vk_usnap_capture() || bound->size <= REGULAR_RAW_LIMIT))
                return 1;
        }
    }
    return 0;
}
