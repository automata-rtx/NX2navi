#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

enum { NVN_TEXTURE_TARGET_2D = 1, NVN_TEXTURE_TARGET_2D_ARRAY, NVN_TEXTURE_TARGET_3D, NVN_STAGE_FS = 4,
       NVN_STAGE_VS = 0, OP_DRAW = 90, OP_DRAW_IDX, OP_DRAW_IDX_IND, VK_PIPE_SUPPORT, GFX_RES_UBO,
       GFX_RES_TEX, GFX_RES_SSBO, REGULAR_BUFFER_UBO, REGULAR_BUFFER_SUBMIT_SNAPSHOT };
typedef uintptr_t VkImage, VkCommandBuffer;
#define VK_NULL_HANDLE 0
#define NVN_HANDLE_TEX(handle) ((int)((handle) & 0xfffff))
typedef struct { uint64_t backing, offset, size; } RcSourceRange;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { VkImage image; uint64_t addr; int gpu_owned, gone, bound; } VkTexImage;
typedef struct { const void *mem; struct { uint64_t size; } L; struct { int target; } d; } tex_t;
typedef struct Tex {
    VkTexImage pub;
    struct Tex *next_at;
    int material_writable, superseded, overwritten, gpu_dirty;
} Tex;
typedef struct {
    tex_t t;
    struct { int set_target, target; } v;
    int cpu_sample_astc_policy, has_view, eligible;
    uint64_t cpu_sample_mapping;
    uint32_t cgen;
    const Tex *ce;
} TexSlot;
typedef struct {
    Tex *entry, *alias;
    uint64_t membership;
    int slot;
    uint16_t type;
} VkCpuSampleSelection;
typedef struct { VkImage image; const tex_t *tex; const VkTexImage *img; } VkExecTarget;
typedef struct GfxShader { int id; uint32_t vertex_inputs; } GfxShader;
typedef struct { int location; } GfxShaderIo;
typedef struct { const GfxShader *vs; } VkPipeState;
typedef struct { int slot; } GfxShaderRes;
typedef struct { int kind, stage; uint32_t count; const GfxShaderRes *res; } VkPipeBinding;
typedef struct { uint32_t pool, n_bindings; VkPipeBinding bindings[3]; } VkPipeInfo;
typedef struct { uint64_t buffer, offset, range; } TestBuffer;
typedef union { TestBuffer buffer; struct { uintptr_t imageView; } image; } VkDescSlot;
typedef struct { int role, provider; uint32_t slot; TestBuffer descriptor; } VkRegularBufferRead;
typedef struct { int bound; uint32_t descriptor; struct { uintptr_t view; RcRegistryPosition position; } read; } CpuDrawSample;
typedef struct {
    uint32_t opcode, opaque_reasons, image_count, companion_writes;
    const GfxShader *shader[8];
    RcRegistryPosition position;
} EffectDeclaration;

#define ORDERED_FEEDBACK_SLOTS 8u
typedef struct { VkCpuSampleSelection selection; uint64_t handle; int slot; } OrderedFeedbackMember;
typedef struct {
    OrderedFeedbackMember members[ORDERED_FEEDBACK_SLOTS];
    const EffectDeclaration *effect;
    VkCommandBuffer command;
    RcRegistryPosition at;
    uint64_t pass;
    uint32_t members_seen;
    int reused;
} OrderedFeedback;
typedef struct {
    OrderedFeedback ordered_feedback;
    const VkDescSlot *ordered_bound_desc;
    struct { RcRegistryPosition at; } ordered_targets;
    struct { uint64_t sup_buf, c0_buf[2]; } B;
    const struct VkExec *regular_scope;
    RcRegistryPosition regular_position;
    uint32_t regular_count, cpu_sample_count;
    VkRegularBufferRead regular_reads[4];
    CpuDrawSample cpu_samples[4];
} DrawCtx;
typedef struct VkExec {
    DrawCtx *dc;
    uint32_t pass_ncolor, pass_serial, target_binding_mask;
    int in_pass, retry;
    struct { uint32_t width; } tonemap_extent;
    VkCommandBuffer cb;
    VkExecTarget color[8], depth;
} VkExec;
static Tex original = {.pub = {.image = 1, .addr = 0x4000}}, replacement;
static Tex *by_key, *by_addr;
static TexSlot tslots[2];
static uint64_t ndirty, sinfo[2], actual_mapping = 1;
static uint32_t agen[2];
static int searches, key_builds, vk_dlaa_swap_img;
static EffectDeclaration *effect_current;
static RcRegistryPosition at;
static int cpu_sample_retry_active(const VkExec *ex) { return ex->retry; }
static const EffectDeclaration *effect_for_program(const VkExec *ex) { return ex->cb ? effect_current : NULL; }
static RcRegistryPosition vk_exec_resource_position(void) { return at; }
static int rc_registry_position_valid(RcRegistryPosition pos) { return pos.scene && pos.ordinal; }
static int rc_registry_position_compare(RcRegistryPosition a, RcRegistryPosition b) {
    return a.scene != b.scene || a.ordinal != b.ordinal;
}
static int rc_range_valid(RcSourceRange a) { return a.backing && a.size && a.offset <= UINT64_MAX - a.size; }
static int rc_range_overlap(RcSourceRange a, RcSourceRange b) {
    return a.offset < b.offset + b.size && b.offset < a.offset + a.size;
}
typedef struct { uint64_t addr; } TexKey;
static void make_key(const tex_t *tex, TexKey *out) { ++key_builds; out->addr = (uintptr_t)tex->mem; }
static Tex *nvn_hm_get(Tex **map, const void *key) { assert(key); ++searches; return *map; }
static int mem_mapping_range_unchanged(uint64_t address, uint64_t size, uint64_t mapping) {
    return address && size && mapping == actual_mapping;
}
static int vk_cpu_sample_direct_type(uint16_t type) { return type == 2 || type == 4 || type == 0x102; }
static int vk_cpu_sample_candidate_locked(int id) { return id >= 0 && id < 2 && tslots[id].eligible; }
static uint32_t gfx_shader_inputs(const GfxShader *shader, GfxShaderIo *outputs) {
    assert(outputs);
    return shader->vertex_inputs;
}
static int nvn_stage_of(int stage) { return stage; }
static int nvn_gpu_only(uint64_t address) { return address >= 0x9000; }
static int cpu_sample_binding(const VkPipeBinding *binding) { return binding->kind == GFX_RES_TEX; }
/* SOURCE */
/* BASE */
/* PACKET */

static int final_selected(VkCpuSampleSelection *selection, TexSlot *slot, int id, Tex **selected_entry) {
    /* FINAL_SELECTION */
    *selected_entry = entry;
    return 1;
}

int main(void) {
    DrawCtx context = {0};
    VkExec ex = {.dc = &context, .pass_serial = 10, .pass_ncolor = 1, .in_pass = 1,
                 .target_binding_mask = 1, .cb = 13};
    TexSlot *slot = &tslots[1];
    *slot = (TexSlot){.t = {.mem = (const void *)0x4000, .L = {32}, .d = {NVN_TEXTURE_TARGET_2D}},
                      .eligible = 1, .cpu_sample_mapping = 1};
    tex_t destination = {.mem = (const void *)0x9000, .L = {32}};
    VkTexImage target = {.addr = 0x9000, .image = 2};
    ex.color[0] = (VkExecTarget){target.image, &destination, &target};
    by_addr = by_key = &original;
    const GfxShader fs = {.id = 1};
    EffectDeclaration declaration = {.opcode = OP_DRAW_IDX, .shader = {[4] = &fs}, .position = {7, 15}};
    effect_current = &declaration;
    at = (RcRegistryPosition){7, 14};
    ordered_feedback_begin(&ex, &fs);
    assert(ordered_feedback_select_locked(&ex, 7, 1, 2));
    assert(searches == 2 && key_builds == 1);
    VkCpuSampleSelection selected;
    assert(ordered_feedback_reuse_locked(&ex, 7, 1, 2, &selected));
    assert(ordered_feedback_reuse_locked(&ex, 7, 1, 2, &selected));
    Tex *entry, *legacy_entry;
    assert(final_selected(&selected, slot, 1, &entry));
    assert(searches == 2 && key_builds == 1);
    assert(base_feedback(slot, 1, 2, &ex) && final_selected(NULL, slot, 1, &legacy_entry) && entry == legacy_entry);
    assert(searches == 6 && key_builds == 3);
    assert(!ordered_feedback_reuse_locked(&ex, 15, 1, 2, NULL));
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 4, NULL));
    assert(!ordered_feedback_reuse_locked(&ex, 7, 0, 2, NULL));
    ++at.ordinal;
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL));
    --at.ordinal;
    ++ex.pass_serial;
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL));
    --ex.pass_serial;
    ++ex.cb;
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL));
    --ex.cb;
    effect_current = NULL;
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL));
    effect_current = &declaration;
    actual_mapping++;
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL) && !base_feedback(slot, 1, 2, &ex));
    --actual_mapping;
    original.gpu_dirty = 1;
    assert(ordered_feedback_reuse_locked(&ex, 7, 1, 2, &selected));
    assert(!final_selected(&selected, slot, 1, &entry) && !final_selected(NULL, slot, 1, &legacy_entry));
    original.gpu_dirty = 0;
    original.material_writable = 1;
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL) && !base_feedback(slot, 1, 2, &ex));
    original.material_writable = 0;
    target.gone = 1;
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL) && !base_feedback(slot, 1, 2, &ex));
    target.gone = 0;
    target.addr = 0x4000;
    destination.mem = (const void *)0x4000;
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL) && !base_feedback(slot, 1, 2, &ex));
    target.addr = 0x9000;
    destination.mem = (const void *)0x9000;
    slot->ce = &replacement;
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL) && !base_feedback(slot, 1, 2, &ex));
    slot->ce = NULL;
    ++ndirty;
    by_addr = &replacement;
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL) && !base_feedback(slot, 1, 2, &ex));
    ++ndirty;
    by_addr = by_key = NULL;
    assert(ordered_feedback_select_locked(&ex, 7, 1, 2));
    assert(ordered_feedback_reuse_locked(&ex, 7, 1, 2, &selected));
    assert(final_selected(&selected, slot, 1, &entry) && !entry);
    ++ndirty;
    by_addr = by_key = &original;
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL));
    declaration.opcode = OP_DRAW_IDX_IND;
    ordered_feedback_begin(&ex, &fs);
    assert(ordered_feedback_select_locked(&ex, 7, 1, 2));
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL));
    // Validate the strict positive without assuming every draw has these witnesses.
    declaration.opcode = OP_DRAW;
    const GfxShaderRes local = {.slot = 4};
    VkPipeInfo pipeline = {.n_bindings = 3, .bindings = {
        {.kind = VK_PIPE_SUPPORT}, {.kind = GFX_RES_UBO, .res = &local}, {.kind = GFX_RES_TEX}}};
    const VkPipeState state = {.vs = &fs};
    const VkDescSlot desc[] = {{.buffer = {23, 0, 8}}, {.buffer = {37, 64, 16}}, {.image = {41}}};
    context.ordered_bound_desc = desc;
    context.ordered_targets.at = at;
    context.B.sup_buf = 23;
    context.regular_scope = &ex;
    context.regular_position = at;
    context.regular_count = context.cpu_sample_count = 1;
    context.regular_reads[0] = (VkRegularBufferRead){REGULAR_BUFFER_UBO, REGULAR_BUFFER_SUBMIT_SNAPSHOT, 4, desc[1].buffer};
    context.cpu_samples[0] = (CpuDrawSample){1, 2, {41, at}};
    assert(ordered_local_bindings_disjoint(&ex, &pipeline, &state, &declaration));
    target.bound = 1;
    assert(!ordered_local_bindings_disjoint(&ex, &pipeline, &state, &declaration));
    target.bound = 0;
    pipeline.pool = 1;
    assert(!ordered_local_bindings_disjoint(&ex, &pipeline, &state, &declaration));
    pipeline.pool = 0;
    ++context.regular_position.ordinal;
    assert(!ordered_local_bindings_disjoint(&ex, &pipeline, &state, &declaration));
    context.regular_position = at;
    context.cpu_samples[0].bound = 0;
    assert(!ordered_local_bindings_disjoint(&ex, &pipeline, &state, &declaration));
    context.cpu_samples[0].bound = 1;
    declaration.opcode = OP_DRAW_IDX;
    assert(!ordered_local_bindings_disjoint(&ex, &pipeline, &state, &declaration));
    declaration.opcode = OP_DRAW;
    ex.retry = 1;
    ordered_feedback_begin(&ex, &fs);
    assert(ordered_feedback_select_locked(&ex, 7, 1, 2));
    assert(!ordered_feedback_reuse_locked(&ex, 7, 1, 2, NULL));
    puts("Ordered feedback differential passed: phase, candidate and final selection use two map reads; mutation falls back.");
    return 0;
}
