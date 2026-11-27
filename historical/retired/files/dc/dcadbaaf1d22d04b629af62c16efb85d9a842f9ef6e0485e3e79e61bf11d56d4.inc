static int stage_named_pool_free(VkExec *ex, int stage) {
    DrawCtx *cx = ex->dc ? ex->dc : dc;
    const uint8_t *ctl, *code;
    uint32_t length;
    if (!find_stage(cx, ex->prog, stage, &ctl, &code, &length)) return 1;
    if (slot_mask_of(cx, ex->prog->serial, stage)) return 0;
    uint32_t index = 0;
    ShaderPacket *packet = shader_packet_find(&cx->shader_packets, ex, stage, 0, 0, &index);
    if (!packet) return 0;
    for (int kind = 0; kind < GFX_RES_KINDS; ++kind) {
        const GfxShaderRes *resources;
        const int count = gfx_shader_resources(packet->shader, kind, &resources);
        for (int i = 0; i < count; ++i)
            if (resources[i].pool) return 0;
    }
    return 1;
}

int vk_exec_draw_named_pool_free(VkExec *ex, int mesh) {
    if (!ex->prog) return 1;
    if (!ex->dc || !ex->prog->serial || resource_prep_mode() != 1 || n_probe_sh || vk_texture_deferred()) return 0;
    return stage_named_pool_free(ex, mesh ? NVN_STAGE_MESH : NVN_STAGE_VS) &&
        stage_named_pool_free(ex, NVN_STAGE_FS) && (!mesh || stage_named_pool_free(ex, NVN_STAGE_TASK));
}


static uint32_t group_peek_named(const VkExec *ex, const op_hdr *h, const op_hdr **end, int *why, uint32_t *end_op) {
    static VkExec state;  // only the replay coordinator probes groups
    state = *ex;
    int ready[2] = {-1, -1};
    uint32_t draws = 0;
    const op_hdr *limit = *end;
    while (h != limit) {
        const void *payload = nvn_op_payload(h);
        if (h->op == OP_JUMP) {
            h = (const op_hdr *)(uintptr_t)((const p_jump *)payload)->target;
            continue;
        }
        if ((h->op == OP_SET_RT && memcmp(&state.rt, payload, sizeof state.rt)) ||
            h->op == OP_SET_TEX_POOL || h->op == OP_SET_SAMP_POOL) break;
        if (h->op == OP_BIND_PROGRAM || h->op == OP_BIND_VATTR) {
            vk_exec_ahead_op(&state, h->op, payload);
            ready[0] = ready[1] = -1;
        }
        const int mesh = h->op == OP_DRAW_MESH || h->op == OP_DRAW_MESH_IND;
        if (mesh || h->op == OP_DRAW || h->op == OP_DRAW_IDX || h->op == OP_DRAW_IDX_IND) {
            if (ready[mesh] < 0) ready[mesh] = vk_exec_draw_named_pool_free(&state, mesh);
            if (!ready[mesh]) break;
            draws++;
        }
        h = nvn_op_next(h);
    }
    if (h != limit) {
        *end = h;
        *why = GE_RUN;
        *end_op = h->op;
        RW.named_blocked++;
    }
    return draws;
}


