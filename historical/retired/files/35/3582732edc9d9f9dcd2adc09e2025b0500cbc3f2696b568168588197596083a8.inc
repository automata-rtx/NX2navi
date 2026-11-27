static int indirect_spare_preflight(VkExec *ex, uint32_t opcode, RcRegistryPosition at) {
    if ((opcode != OP_DRAW && opcode != OP_DRAW_IDX) || !indirect_pool.current ||
        indirect_pool.last_program != ex->prog->serial) return 0;
    const IndirectRoot *prior = &indirect_pool.root[indirect_pool.current - 1];
    if (vk_texture_table_cut_pool(prior->cut) != nvn_texture_pool_publication_identity(ex->tex_pool).incarnation) return 0;
    static int mode;
    if (!mode) mode = rt_knob("TEXTURE_INDIRECT_SPARE", "1") == 1 ? 1 : -1;
    if (mode < 0) return 0;
    if (!pool_indirect_spare) {
        // Optional Vulkan admission happens before opening this draw's resource scope. Failure therefore
        // still has the original prefix path, and the budget adds at most one physical bank.
        uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + 1;
        if (indirect_pool.spare_allocation_frame == frame) return 0;
        indirect_pool.spare_allocation_frame = frame;
        int index = sampler_overflow_admit(0);
        if (index < 0) { indirect_pool.spare_refused++; return 0; }
        pool_indirect_spare = index + 1;
    }
    int index = pool_indirect_spare - 1;
    if (__atomic_load_n(&sampler_sets[index].lease.users, __ATOMIC_ACQUIRE)) {
        indirect_pool.spare_refused++;
        return 0;
    }
    ex->dc->indirect_spare_at = at;
    indirect_pool.spare_permits++;
    return 1;
}

