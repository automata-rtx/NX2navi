#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    OP_JUMP, OP_SET_RT, OP_SET_TEX_POOL, OP_SET_SAMP_POOL, OP_BIND_PROGRAM, OP_BIND_VATTR,
    OP_DRAW_MESH, OP_DRAW_MESH_IND, OP_DRAW, OP_DRAW_IDX, OP_DRAW_IDX_IND, OP_END, GE_RUN,
    GFX_RES_KINDS = 4, NVN_STAGE_VS = 0, NVN_STAGE_FS = 4, NVN_STAGE_TASK = 6, NVN_STAGE_MESH = 7
};
typedef struct { int pool; } GfxShaderRes;
typedef struct { GfxShaderRes res[GFX_RES_KINDS]; } GfxShader;
typedef struct { const GfxShader *shader; } ShaderPacket;
typedef struct { ShaderPacket packets[8]; } ShaderPackets;
typedef struct DrawCtx { ShaderPackets shader_packets; } DrawCtx;
typedef struct {
    uint64_t serial;
    uint32_t bound_stages, answer_mask, format;
} Program;
typedef struct {
    DrawCtx *dc;
    const Program *prog;
    uint32_t rt, format;
} VkExec;
typedef struct { unsigned op; uintptr_t data; } op_hdr;
typedef struct { uintptr_t target; } p_jump;
static DrawCtx *dc;
static int n_probe_sh;
static int deferred, prep = 1;
static struct { uint64_t named_blocked; } RW;
static int resource_prep_mode(void) { return prep; }
static int vk_texture_deferred(void) { return deferred; }
static int find_stage(DrawCtx *cx, const Program *program, int stage, const uint8_t **ctl,
                      const uint8_t **code, uint32_t *length) {
    (void)cx; (void)ctl; (void)code; (void)length;
    return !!(program->bound_stages & (1u << stage));
}
static uint32_t slot_mask_of(DrawCtx *cx, uint64_t serial, int stage) {
    (void)cx; (void)stage;
    return serial == 4;
}
static ShaderPacket *shader_packet_find(ShaderPackets *packets, const VkExec *ex, int stage,
                                       uint32_t gen, uint32_t mask, uint32_t *index) {
    assert(gen == 0 && mask == 0);
    (void)index;
    return ex->prog->format == ex->format && packets->packets[stage].shader ? &packets->packets[stage] : NULL;
}
static int gfx_shader_resources(const GfxShader *shader, int kind, const GfxShaderRes **resources) {
    *resources = &shader->res[kind];
    return 1;
}
static const void *nvn_op_payload(const op_hdr *op) { return &op->data; }
static const op_hdr *nvn_op_next(const op_hdr *op) { return op + 1; }
static void vk_exec_ahead_op(VkExec *state, unsigned opcode, const void *payload) {
    if (opcode == OP_BIND_PROGRAM) state->prog = (const Program *)*(const uintptr_t *)payload;
    else if (opcode == OP_BIND_VATTR) state->format = (uint32_t)*(const uintptr_t *)payload;
}

#include "extracted-groups.inc"

int main(void) {
    const GfxShader clean = {0}, pooled = {.res = {{0}, {1}}};
    const Program static_draw = {.serial = 3, .bound_stages = 1u << NVN_STAGE_FS, .format = 1};
    const Program dynamic_draw = {.serial = 4, .bound_stages = 1u << NVN_STAGE_FS, .format = 1};
    const Program mesh_draw = {.serial = 5, .bound_stages = 1u << NVN_STAGE_MESH, .format = 1};
    DrawCtx ctx = {0};
    VkExec ex = {.dc = &ctx, .prog = &static_draw, .rt = 1, .format = 1};
    assert(!vk_exec_draw_named_pool_free(&ex, 0));
    ctx.shader_packets.packets[NVN_STAGE_FS].shader = &clean;
    assert(vk_exec_draw_named_pool_free(&ex, 0));
    ctx.shader_packets.packets[NVN_STAGE_FS].shader = &pooled;
    assert(!vk_exec_draw_named_pool_free(&ex, 0));
    ctx.shader_packets.packets[NVN_STAGE_FS].shader = &clean;
    ex.prog = &dynamic_draw;
    assert(!vk_exec_draw_named_pool_free(&ex, 0));
    ex.prog = &mesh_draw;
    assert(!vk_exec_draw_named_pool_free(&ex, 1));
    ctx.shader_packets.packets[NVN_STAGE_MESH].shader = &clean;
    assert(vk_exec_draw_named_pool_free(&ex, 1));
    ex.prog = &static_draw;

    op_hdr ops[] = {
        {OP_DRAW_IDX, 0}, {OP_DRAW_IDX, 0}, {OP_BIND_PROGRAM, (uintptr_t)&dynamic_draw},
        {OP_DRAW_MESH, 0}, {OP_DRAW_IDX, 0}, {OP_END, 0}
    };
    const op_hdr *end = &ops[5];
    int why = -1;
    unsigned opcode = 0;
    assert(group_peek_named(&ex, ops, &end, &why, &opcode) == 2);
    assert(end == &ops[3] && why == GE_RUN && opcode == OP_DRAW_MESH && RW.named_blocked == 1);
    assert(ex.prog == &static_draw && ex.format == 1);

    ops[2] = (op_hdr){OP_SET_RT, 2};
    end = &ops[5];
    assert(group_peek_named(&ex, ops, &end, &why, &opcode) == 2 && end == &ops[2]);
    ops[2] = (op_hdr){OP_SET_SAMP_POOL, 0};
    end = &ops[5];
    assert(group_peek_named(&ex, ops, &end, &why, &opcode) == 2 && end == &ops[2]);
    ops[2] = (op_hdr){OP_BIND_VATTR, 2};
    ops[3] = (op_hdr){OP_DRAW_IDX, 0};
    end = &ops[5];
    assert(group_peek_named(&ex, ops, &end, &why, &opcode) == 2 && end == &ops[3]);
    ops[2] = (op_hdr){OP_JUMP, (uintptr_t)&ops[4]};
    end = &ops[5];
    assert(group_peek_named(&ex, ops, &end, &why, &opcode) == 3 && end == &ops[5]);
    return 0;
}
