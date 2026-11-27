#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vk_bind_recipe.h"
#include "resource_core_registry.h"
#include "replay_work_trace.h"
typedef struct CbRes { int identity; } CbRes;
#include "draw-packet-types.inc"

#define SUPPORT_BYTES 32
#define PC_NOW(cx) 0
#define PC_GUARD_RETURN(ex, reason, value) return (value)
typedef struct DrawCtx {
    CbRes *res;
    PreparedBindings *prepared_last, *prep_hot[PREP_N];
    uint32_t prep_dirty[VK_BR_GROUPS];
    uint16_t prep_lookup[PREP_BUCKETS];
    uint32_t c0_binst;
    int mo_ovr_on;
    struct { unsigned cache_probes, builds, descriptors, reused, snapshot_reused, aggregate_skipped, resolved, ordered; } prep_stats;
    struct { unsigned local_slots, local_hits, sampled_members, sampled_reused; } prep_residency;
    struct {
        int sup_valid, c0_valid[2];
        float sup_in[3];
        VkBuffer sup_buf, c0_buf[2];
        VkDeviceSize sup_off, c0_off[2];
        struct { p_bind_buf ssbo[16]; uint32_t binst; } c0_in[2];
    } B;
} DrawCtx;
VkExecFrame vk_exec_frame;
static int route_cadence_on = 1;
unsigned rt_trace;
static uint32_t slots = 15, epoch = 6, samplers = 7;
static uint64_t memory = 10, capture = 1, snapshot = 2, authority = 11, mapping = 12, protection = 13;
static RcRegistryPosition position = {5, 17};
static int defer, lease_valid = 1, proof_valid = 1, reuse_mode = 1;
static uint32_t lease_checks, proof_checks, counted, texture_lookups, texture_locks, texture_checks;
static int invalidate_during_resolution;
static uint64_t trace_counts[RWT_COUNT_COUNT];

uint64_t vk_mem_gen(void) { return memory; }
uint64_t vk_usnap_gen(void) { return snapshot; }
uint64_t vk_usnap_capture(void) { return capture; }
uint32_t vk_texture_slots_gen(void) { return slots; }
uint32_t vk_texture_epoch(void) { return epoch; }
uint32_t vk_sampler_gen(void) { return samplers; }
int vk_usnap_lease_valid(const VkUsnapLease *lease) { lease_checks++; return lease_valid && lease->capture == capture; }
int vk_usnap_proof_valid(VkUsnapProof *proof) { (void)proof; proof_checks++; return proof_valid; }
RcRegistry *rc_registry_runtime(void) { return NULL; }
uint64_t rc_registry_authority_epoch(RcRegistry *unused) { (void)unused; return authority; }
uint64_t mem_mapping_serial(void) { return mapping; }
uint64_t mem_protection_serial(void) { return protection; }
RcRegistryPosition vk_exec_resource_position(void) { return position; }
int vk_texture_deferred(void) { return defer; }
void vk_texture_lock(void) { texture_locks++; }
void vk_texture_unlock(void) {}
static int td_mode(void) { return reuse_mode; }
const VkTexImage *vk_dlaa_swap_img;
static int twin_dispatch;
static uint64_t token_of(uint64_t handle) { return handle + 1; }
static int slot_still(uint32_t *seen, uint64_t token, uint64_t handle, uint32_t gen) {
    if (*seen == gen) return 1;
    if (token != token_of(handle)) return 0;
    *seen = gen;
    return 1;
}
static int vk_texture_binding_current_locked(int id, VkImage image) {
    (void)id; (void)image; texture_checks++; return 0;
}
static void direct_native_selected_locked(VkExec *ex, uint64_t h, VkImage image, VkImageView view) {
    (void)ex; (void)h; (void)image; (void)view;
}
static int in_fbl(const VkExec *ex, VkImage image) { (void)ex; (void)image; return 0; }
static uint64_t bt_now(void) { return 0; }
static int c0_on(void) { return 1; }
static void tex_info(VkExec *ex, const GfxShaderRes *resource, uint64_t handle, int storage, int separate,
                     VkDescriptorImageInfo *out, VkImage *image) {
    (void)ex; (void)resource; (void)storage; (void)separate;
    *image = (VkImage)(uintptr_t)handle;
    *out = (VkDescriptorImageInfo){(VkSampler)1, (VkImageView)(uintptr_t)handle, VK_IMAGE_LAYOUT_GENERAL};
    texture_lookups++;
    if (invalidate_during_resolution) { slots++; invalidate_during_resolution = 0; }
}
static void prepared_check(VkExec *ex, const VkBindRecipeOp *operation, const PreparedBindings *p, uint32_t slot,
                           int hit, const PreparedSlot *prior, const VkDescSlot *before, const VkDescSlot *after) {
    (void)ex; (void)operation; (void)p; (void)slot; (void)prior; (void)before; (void)after;
    assert(!hit);
}
static int prepared_texture_reusable(const VkExec *ex) { return authority && !ex->dc->mo_ovr_on && reuse_mode; }
static void count_use(DrawCtx *cx, int cls, int use, uint64_t bytes) {
    (void)cx; assert(cls == VK_MCLS_DEVICE && use == VK_MUSE_UBO); counted += bytes;
}
static void support_in(const VkExec *ex, float input[3]) {
    input[0] = ex->pass_w;
    input[1] = ex->pass_h;
    input[2] = ex->point_size;
}
#undef RWT_COUNT
#define RWT_COUNT(key, value) (trace_counts[key] += (value))
#include "draw-packet-functions.inc"

static void check_fast_path(void) {
    const GfxShaderRes ubo = {.slot = 3}, sampled = {.slot = 8, .type = 3};
    VkPipeBinding bindings[] = {
        {.stage = GFX_STAGE_VS, .kind = VK_PIPE_SUPPORT, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .binding = 0, .count = 1},
        {.stage = GFX_STAGE_VS, .kind = GFX_RES_UBO, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .binding = 1, .count = 1, .res = &ubo},
        {.stage = GFX_STAGE_FS, .kind = GFX_RES_TEX, .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .binding = 0, .count = 12, .set = 1, .res = &sampled},
    };
    VkPipeInfo info = {.layout = (VkPipelineLayout)5, .bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .n_sets = 2, .n_bindings = 3, .bindings = bindings, .push1 = 1,
        .set_layout = (VkDescriptorSetLayout)55, .tpl = {(VkDescriptorUpdateTemplate)1, (VkDescriptorUpdateTemplate)2}};
    VkBindRecipe *recipe = vk_bind_recipe_create(&info, 0);
    assert(recipe && recipe->only_reads && recipe->n_desc == 14 && recipe->support_op == 1);
    assert(recipe->image_ops[0] == 4 && recipe->cpu_sample_ops[0] == 4 && recipe->cpu_sample_watched);
    assert(recipe->sets[0].local_buffers == 1 && recipe->sets[0].local_op[0] == 1);
    assert(!recipe->writable_buffers[0] && !recipe->writable_images[0]);

    CbRes owner = {1}, other = {2};
    DrawCtx cx = {.res = &owner, .B = {.sup_valid = 1, .sup_in = {100, 200, 1}, .sup_buf = (VkBuffer)33, .sup_off = 64}};
    VkExec ex = {.dc = &cx, .fence = 42, .pass_w = 100, .pass_h = 200, .point_size = 1};
    ex.ubo[0][0] = (p_bind_buf){.addr = 0x1000, .size = 128};
    PreparedSlot slots_by_desc[14] = {0};
    slots_by_desc[1] = (PreparedSlot){.input = {0x1000, 128}, .lease = {.capture = capture},
        .count = {.cls = VK_MCLS_DEVICE, .use = VK_MUSE_UBO, .has = 1, .n = 128}, .valid = 1};
    VkDescSlot data[14] = {{.buffer = {cx.B.sup_buf, cx.B.sup_off, SUPPORT_BYTES}}};
    DescriptorPacket packet[2] = {{.bytes = 2 * sizeof(VkDescSlot)}, {.bytes = 12 * sizeof(VkDescSlot)}};
    PreparedBindings p = {.recipe = recipe, .owner = &owner, .fence = 42, .capture = capture,
        .slot = slots_by_desc, .desc = data, .cpu_sample_ineligible = 1, .cpu_sample_generation = slots};
    p.set[0].packet = &packet[0];
    p.set[0].allocated = (VkDescriptorSet)7;
    p.set[1].packet = &packet[1];
    PreparedGroup *group = &p.set[1].group[VK_BR_GROUP_TEXTURE];
    *group = (PreparedGroup){.sealed = 1, .flags = PREP_TEXTURE, .texture_position = {5, 11},
        .texture_next_write = {5, 19}, .texture_mapping = mapping, .texture_protection = protection,
        .stamp = {.mem = memory, .authority = authority, .textures = slots, .texture_epoch = epoch, .samplers = samplers}};

    cx.prepared_last = &p;
    assert(prepared_cpu_sample_generation(&ex, recipe) == slots);
    assert(prepared_resolve_read_only(&ex, &p));
    assert(counted == 128 && lease_checks == 1 && !proof_checks);
    assert(cx.prep_stats.aggregate_skipped == 12 && cx.prep_residency.local_hits == 1);
    assert(vk_exec_frame.bind_reused == 13 && trace_counts[RWT_COUNT_STABLE_DESC] == 14);
    DescriptorState state = {.layout = info.layout, .bound = {p.set[0].allocated, 0}, .last = {p.set[0].allocated, 0},
        .last_layout = {info.set_layout, 0}, .last_packet = {p.set[0].packet, NULL},
        .push_packet = {NULL, p.set[1].packet}, .pushed = {0, 1}};
    assert(prepared_bound_sets(&info, &p, &state, 1) == 3);
    assert(!prepared_bound_sets(&info, &p, &state, 0));
    state.pushed[1] = 0;
    assert(!prepared_bound_sets(&info, &p, &state, 1));
    state.pushed[1] = 1;
    state.bound[0] = VK_NULL_HANDLE;
    assert(!prepared_bound_sets(&info, &p, &state, 1));

    cx.prep_dirty[VK_BR_GROUP_TEXTURE] = 2; // bind notification or copied state
    assert(!prepared_cpu_sample_generation(&ex, recipe));
    assert(!prepared_resolve_read_only(&ex, &p));
    cx.prep_dirty[VK_BR_GROUP_TEXTURE] = 0;
    slots++;
    assert(!prepared_cpu_sample_generation(&ex, recipe));
    assert(!prepared_resolve_read_only(&ex, &p));
    slots--;
    ex.fence++;
    assert(!prepared_cpu_sample_generation(&ex, recipe));
    ex.fence--;
    cx.res = &other;
    assert(!prepared_cpu_sample_generation(&ex, recipe));
    cx.res = &owner;
    capture++;
    assert(!prepared_cpu_sample_generation(&ex, recipe));
    assert(!prepared_resolve_read_only(&ex, &p));
    capture--;
    ex.ubo[0][0].size++;
    assert(!prepared_resolve_read_only(&ex, &p));
    ex.ubo[0][0].size--;
    lease_valid = 0;
    assert(!prepared_resolve_read_only(&ex, &p));
    lease_valid = 1;
    position.ordinal = 19;
    assert(!prepared_resolve_read_only(&ex, &p));
    position.ordinal = 10;
    assert(!prepared_resolve_read_only(&ex, &p));
    position.ordinal = 17;
    samplers++;
    assert(!prepared_resolve_read_only(&ex, &p));
    samplers--;
    mapping++;
    assert(!prepared_resolve_read_only(&ex, &p));
    mapping--;
    protection++;
    assert(!prepared_resolve_read_only(&ex, &p));
    protection--;
    authority++;
    assert(!prepared_resolve_read_only(&ex, &p));
    authority--;
    epoch++;
    assert(!prepared_resolve_read_only(&ex, &p));
    epoch--;
    defer = 1;
    assert(!prepared_resolve_read_only(&ex, &p));
    defer = 0;
    ex.point_size++;
    assert(!prepared_resolve_read_only(&ex, &p));
    ex.point_size--;
    assert(prepared_resolve_read_only(&ex, &p) && counted == 256);

    const VkBindRecipeOp *op = &recipe->op[2];
    for (uint32_t i = 0; i < op->count; i++) {
        uint32_t j = op->first + i;
        uint64_t handle = 100 + i;
        ex.tex[NVN_STAGE_FS][8 + i] = handle;
        slots_by_desc[j].texture = (TexMemo){.h = handle, .tok = token_of(handle), .authority = authority,
            .gen = slots, .ep = epoch, .sg = samplers, .valid = 1, .image = (VkImage)(uintptr_t)handle};
    }
    ex.tex[NVN_STAGE_FS][12] = 900;
    prepared_images(&ex, op, &p, PREP_TEXTURE_CERTIFICATE);
    assert(texture_locks == 1 && texture_lookups == 1 && texture_checks == 0);
    assert(trace_counts[RWT_COUNT_TEXTURE_MEMBER_SKIP] == 11);
    assert(p.desc[op->first + 4].image.imageView == (VkImageView)900);
    ex.tex[NVN_STAGE_FS][12] = 901;
    invalidate_during_resolution = 1;
    prepared_images(&ex, op, &p, PREP_TEXTURE_CERTIFICATE);
    assert(texture_locks == 2 && texture_lookups == 9 && texture_checks == 7);
    assert(trace_counts[RWT_COUNT_TEXTURE_MEMBER_SKIP] == 15);
    assert(p.desc[op->first + 4].image.imageView == (VkImageView)901);
    slots--;

    const GfxShaderRes driver = {.slot = 0};
    bindings[1].res = &driver;
    VkBindRecipe *c0_recipe = vk_bind_recipe_create(&info, 0);
    assert(c0_recipe && c0_recipe->only_reads && c0_recipe->driver_bank_op[0] == 2);
    p.recipe = c0_recipe;
    cx.B.c0_valid[0] = 1;
    cx.B.c0_buf[0] = (VkBuffer)23;
    cx.B.c0_off[0] = 321;
    data[1].buffer = (VkDescriptorBufferInfo){cx.B.c0_buf[0], cx.B.c0_off[0], VK_C0_BYTES};
    assert(prepared_resolve_read_only(&ex, &p));
    ex.ssbo[0][2].addr++;
    assert(!prepared_resolve_read_only(&ex, &p));
    ex.ssbo[0][2].addr--;
    cx.c0_binst++;
    assert(!prepared_resolve_read_only(&ex, &p));
    cx.c0_binst--;
    free(c0_recipe);
    bindings[1].res = &ubo;

    GfxShaderRes write = {.slot = 8, .type = 3, .flags = 4};
    bindings[2].kind = GFX_RES_IMG;
    bindings[2].res = &write;
    bindings[2].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    VkBindRecipe *mixed = vk_bind_recipe_create(&info, 0);
    assert(mixed && mixed->writable_images[0] == 4 && !mixed->only_reads);
    p.recipe = mixed;
    assert(!prepared_resolve_read_only(&ex, &p));
    write.flags = 1;
    bindings[2].kind = GFX_RES_SSBO;
    bindings[2].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    VkBindRecipe *buffer_writer = vk_bind_recipe_create(&info, 0);
    assert(buffer_writer && buffer_writer->writable_buffers[0] == 4 && !buffer_writer->only_reads);
    p.recipe = buffer_writer;
    assert(!prepared_resolve_read_only(&ex, &p));
    free(buffer_writer);
    free(mixed);
    free(recipe);
}

int main(void) {
    check_fast_path();
    puts("draw packets: two steady draws consumed 24 sampled descriptors and two uniform leases without reconstruction");
    puts("draw packets: late slot replacement, dirty inputs, stale owner/capture, layout disturbance, writer deadline and mixed writers require the ordinary path");
    puts("draw packets: changing one array slot resolved one of 12; change during resolution rechecked all seven later members");
    return 0;
}
