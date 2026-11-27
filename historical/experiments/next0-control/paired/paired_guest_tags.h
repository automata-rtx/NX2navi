// Capture-only code. The draw already resolved targets and selected its live shader stages.
static uint64_t paired_tag_word(uint64_t tag, uint32_t value) {
    return (tag ^ value) * 1099511628211ull;
}

static uint64_t paired_shader_tag(VkExec *ex, int vertex_stage, int fragment, int task) {
    static _Thread_local struct { const prog_t *program; uint64_t serial, tag; unsigned stages; } cache[128];
    const prog_t *program = ex->prog;
    const unsigned slot = (unsigned)(program->serial * 0x9e3779b97f4a7c15ull >> 57);
    const unsigned stage_mask = (1u << vertex_stage) | (fragment ? 1u << NVN_STAGE_FS : 0) |
                                (task ? 1u << NVN_STAGE_TASK : 0);
    if (program->serial && cache[slot].program == program && cache[slot].serial == program->serial &&
        cache[slot].stages == stage_mask) return cache[slot].tag;
    uint64_t tag = paired_tag_word(14695981039346656037ull, stage_mask);
    for (unsigned stage = 0; stage <= NVN_STAGE_TASK; stage++) {
        if (!(stage_mask & (1u << stage))) continue;
        const uint8_t *control, *code;
        uint32_t len;
        if (!find_stage(ex->dc, program, (int)stage, &control, &code, &len) || !len || len > (1u << 20))
            return 0;
        tag = paired_tag_word(paired_tag_word(tag, stage), len);
        for (uint32_t i = 0; i < len; i++) tag = paired_tag_word(tag, code[i]);
    }
    cache[slot].program = program;
    cache[slot].serial = program->serial;
    cache[slot].stages = stage_mask;
    cache[slot].tag = tag;
    return tag;
}

static void paired_success_tags(VkExec *ex, int vertex_stage, int fragment, int task) {
    if (!pg_current_draw()) return;
    PG_SCOPE(paired_sign, PG_SIGNATURE);
    const uint32_t attachments[] = {ex->pass_w, ex->pass_h, ex->pass_layers, ex->pass_samples,
        ex->pass_ncolor, ex->pass_depth, ex->pass_stencil};
    uint64_t tag = 14695981039346656037ull;
    for (unsigned i = 0; i < sizeof attachments / sizeof *attachments; i++) tag = paired_tag_word(tag, attachments[i]);
    for (unsigned i = 0; i < ex->pass_ncolor && i < 8; i++) tag = paired_tag_word(tag, ex->pass_color[i]);
    pg_draw_tags(paired_shader_tag(ex, vertex_stage, fragment, task), tag);
}
