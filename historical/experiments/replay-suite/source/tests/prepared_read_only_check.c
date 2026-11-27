#include "prepared_read_only_under_test.h"

VkExecFrame vk_exec_frame;
const VkTexImage *vk_dlaa_swap_img;
unsigned rt_trace;
int route_cadence_on;
static uint64_t memory = 1, snapshots = 1, mapping = 1;
static uint32_t samplers = 1;
static int deferred, snapshot_allowed = 1;
static unsigned calls[VK_BR_KINDS], texture_lookups, writes;
static uint64_t census;
static RcRegistryPosition position = {1, 2}, next_write = {1, 10};
static int drop_on_write;
static unsigned stable_hits;
static uint64_t clock_ns;
uint64_t plat_now_ns(void) { return ++clock_ns; }

uint64_t vk_mem_gen(void) { return memory; }
uint64_t vk_usnap_gen(void) { return snapshots; }
uint64_t mem_mapping_serial(void) { return mapping; }
uint64_t mem_protection_serial(void) { return 1; }
uint32_t vk_texture_slots_gen(void) { return 1; }
uint32_t vk_texture_epoch(void) { return 1; }
uint32_t vk_sampler_gen(void) { return samplers; }
int vk_texture_deferred(void) { return deferred; }
void vk_texture_lock(void) {}
void vk_texture_unlock(void) {}
RcRegistry *rc_registry_runtime(void) { return NULL; }
uint64_t rc_registry_authority_epoch(RcRegistry *registry) { (void)registry; return 1; }
RcRegistryPosition vk_exec_resource_position(void) { return position; }
int vk_texture_binding_receipt_locked(int id, VkImage image, RcRegistryPosition *future) {
    assert(id == 1 && image);
    texture_lookups++;
    if (future) *future = next_write;
    return 1;
}

int vk_usnap_lease_valid(const VkUsnapLease *lease) { return snapshot_allowed && lease->capture == snapshots; }
void vk_usnap_proof_begin(VkUsnapProof *proof) { *proof = (VkUsnapProof){.capture = snapshots}; }
int vk_usnap_proof_add(VkUsnapProof *proof, const VkUsnapLease *lease) {
    return proof->capture == lease->capture && snapshot_allowed;
}
int vk_usnap_proof_end(VkUsnapProof *proof) { return proof->capture == snapshots && snapshot_allowed; }
int vk_usnap_proof_end_into(VkUsnapProof *from, VkUsnapProof *to) {
    *to = *from;
    return vk_usnap_proof_end(to);
}
int vk_usnap_proof_valid(VkUsnapProof *proof) { return vk_usnap_proof_end(proof); }
int vk_usnap_proof_inherit(VkUsnapProof *to, const VkUsnapProof *from) { return to->capture == from->capture; }

void rt_fatal(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    abort();
}
static int c0_on(void) { return 1; }
static int td_mode(void) { return 1; }
static int slot_still(uint32_t *generation, uint64_t token, uint64_t handle, uint32_t current) {
    *generation = current;
    return token == handle;
}
static void count_use(DrawCtx *cx, int type, int use, uint64_t bytes) {
    (void)cx;
    assert(type == VK_MCLS_SCRATCH && use == VK_MUSE_UBO);
    census += bytes;
}

static void prepared_support(VkExec *ex, const VkBindRecipeOp *op, PreparedBindings *p, int check) {
    (void)check;
    calls[op->kind]++;
    DrawCtx *cx = ex->dc;
    VkDescSlot *desc = &p->desc[op->first], before = *desc;
    support_in(ex, cx->B.sup_in);
    cx->B.sup_valid = 1;
    cx->B.sup_buf = (VkBuffer)(uintptr_t)1;
    cx->B.sup_off = ex->pass_w;
    desc->buffer = (VkDescriptorBufferInfo){cx->B.sup_buf, cx->B.sup_off, SUPPORT_BYTES};
    prepared_changed(p, op, op->first, &before);
}
static void prepared_uniforms(VkExec *ex, const VkBindRecipeOp *op, PreparedBindings *p, int check) {
    (void)check;
    const uint32_t j = op->first;
    DrawCtx *cx = ex->dc;
    VkDescSlot *desc = &p->desc[j], before = *desc;
    const VkBindRecipeInput *input = &p->recipe->input[j];
    calls[op->kind]++;
    if (!input->slot) {
        const unsigned stage = op->stage;
        cx->B.c0_valid[stage] = 1;
        cx->B.c0_in[stage].binst = cx->c0_binst;
        memcpy(cx->B.c0_in[stage].ssbo, ex->ssbo[stage], sizeof ex->ssbo[stage]);
        cx->B.c0_buf[stage] = (VkBuffer)(uintptr_t)(2 + stage);
        cx->B.c0_off[stage] = cx->c0_binst + ex->ssbo[stage][0].addr;
        desc->buffer = (VkDescriptorBufferInfo){cx->B.c0_buf[stage], cx->B.c0_off[stage], VK_C0_BYTES};
    } else {
        const p_bind_buf *bound = prepared_buffer(ex, input);
        PreparedSlot *slot = &p->slot[j];
        prepared_refresh_record(p, op, j);
        slot->valid = 1;
        slot->input[0] = bound->addr;
        slot->input[1] = bound->size;
        slot->mem_gen = memory;
        slot->snap_gen = snapshots;
        slot->lease.capture = snapshot_allowed ? snapshots : 0;
        slot->count = (PbCount){.has = 1, .cls = VK_MCLS_SCRATCH, .use = VK_MUSE_UBO, .n = bound->size};
        desc->buffer = (VkDescriptorBufferInfo){(VkBuffer)(uintptr_t)(4 + !snapshot_allowed),
            bound->addr, bound->size};
        count_use(cx, VK_MCLS_SCRATCH, VK_MUSE_UBO, bound->size);
    }
    prepared_changed(p, op, j, &before);
}
static void prepared_storage(VkExec *ex, const VkBindRecipeOp *op, PreparedBindings *p, int check) {
    (void)ex; (void)p; (void)check;
    calls[op->kind]++;
    if (op->binding->res->flags & 1) {
        writes++;
        if (drop_on_write) { snapshot_allowed = 0; memory++; }
    }
}
static void prepared_images(VkExec *ex, const VkBindRecipeOp *op, PreparedBindings *p, int check) {
    (void)check;
    const uint32_t j = op->first;
    VkDescSlot *desc = &p->desc[j], before = *desc;
    uint64_t handle = prepared_handle(ex, &p->recipe->input[j]);
    calls[op->kind]++;
    assert(op->kind == VK_BR_TEXTURE && handle == 1);
    prepared_refresh_record(p, op, j);
    const VkImage image = (VkImage)(uintptr_t)(position.ordinal >= next_write.ordinal && next_write.ordinal ? 9 : 8);
    desc->image = (VkDescriptorImageInfo){(VkSampler)(uintptr_t)samplers, (VkImageView)image,
        ex->nfbl ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT : VK_IMAGE_LAYOUT_GENERAL};
    desc->w[2] = (uint32_t)desc->image.imageLayout;
    p->slot[j].texture = (TexMemo){.h = handle, .tok = handle, .authority = 1, .gen = 1, .ep = 1,
        .sg = samplers, .valid = !deferred, .image = image, .out = desc->image};
    prepared_changed(p, op, j, &before);
}
static void prepared_texels(VkExec *ex, const VkBindRecipeOp *op, PreparedBindings *p, int check) {
    (void)ex; (void)p; (void)check;
    calls[op->kind]++;
}

static void reset_calls(void) {
    memset(calls, 0, sizeof calls);
    census = 0;
    texture_lookups = 0;
}

static void resolve_draw(VkExec *ex, PreparedBindings *p, int check, int graphics) {
    if (!check && graphics && prepared_resolve_read_only(ex, p)) stable_hits++;
    else prepared_resolve(ex, p, check, graphics);
}

static void check_read_only(void) {
    DrawCtx *cx = calloc(1, sizeof *cx);
    assert(cx);
    GfxShaderRes global = {.slot = 0}, object = {.slot = 3}, texture = {.slot = 1};
    VkPipeBinding bindings[] = {
        {.binding = 0, .stage = GFX_STAGE_VS, .kind = VK_PIPE_SUPPORT, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
        {.binding = 1, .stage = GFX_STAGE_VS, .kind = GFX_RES_UBO, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .res = &global},
        {.binding = 2, .stage = GFX_STAGE_VS, .kind = GFX_RES_UBO, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .res = &object},
        {.binding = 0, .stage = GFX_STAGE_FS, .kind = GFX_RES_TEX, .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .res = &texture, .set = 1},
    };
    VkPipeInfo info = {.bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS, .n_sets = 2, .n_bindings = 4, .bindings = bindings,
        .tpl = {(VkDescriptorUpdateTemplate)(uintptr_t)1, (VkDescriptorUpdateTemplate)(uintptr_t)2}};
    VkBindRecipe *recipe = vk_bind_recipe_create(&info, 0);
    assert(recipe && recipe->only_reads && recipe->support_op == 1 && recipe->driver_bank_op[0] == 2 &&
           recipe->sets[0].local_buffers == 1 && recipe->sets[1].stable_desc[VK_BR_GROUP_TEXTURE] == 1);
    VkDescSlot desc[4] = {0}, expected[4];
    PreparedSlot slots[4] = {0};
    PreparedBindings p = {.recipe = recipe, .slot = slots, .desc = desc};
    VkExec ex = {.dc = cx, .pass_w = 800, .pass_h = 600};
    ex.ubo[0][0] = (p_bind_buf){.addr = 0x1000, .size = 32};
    ex.tex[1][1] = 1;
    resolve_draw(&ex, &p, 0, 1);
    assert(!p.set[0].group[VK_BR_GROUP_BUFFER].sealed && p.set[1].group[VK_BR_GROUP_TEXTURE].sealed);
    assert(slots[2].lease.capture == snapshots && !stable_hits);
    memcpy(expected, desc, sizeof desc);
    const uint64_t snapshot_hits = cx->prep_stats.snapshot_reused;
    reset_calls();
    resolve_draw(&ex, &p, 0, 1);
    assert(!memcmp(desc, expected, sizeof desc) && !p.changed_sets);
    assert(!calls[VK_BR_SUPPORT] && !calls[VK_BR_UBO] && !calls[VK_BR_TEXTURE] && !texture_lookups);
    assert(census == 32 && cx->prep_stats.snapshot_reused == snapshot_hits + 1);
    assert(stable_hits == 1);
    reset_calls();
    resolve_draw(&ex, &p, 1, 1);
    assert(calls[VK_BR_SUPPORT] && calls[VK_BR_UBO] && calls[VK_BR_TEXTURE]);
    assert(!memcmp(desc, expected, sizeof desc) && census == 32);

    ex.pass_w++;
    resolve_draw(&ex, &p, 0, 1);
    assert(p.changed_sets == 1 && desc[0].buffer.offset == ex.pass_w);
    cx->c0_binst++;
    resolve_draw(&ex, &p, 0, 1);
    assert(p.changed_sets == 1 && desc[1].buffer.offset == cx->c0_binst);
    ex.ssbo[0][0].addr = 0x50;
    resolve_draw(&ex, &p, 0, 1);
    assert(p.changed_sets == 1 && desc[1].buffer.offset == cx->c0_binst + ex.ssbo[0][0].addr);
    ex.ubo[0][0].addr = 0x2000;
    cx->prep_dirty[VK_BR_GROUP_BUFFER] = 1;
    resolve_draw(&ex, &p, 0, 1);
    assert(p.changed_sets == 1 && desc[2].buffer.offset == 0x2000);
    assert(slots[2].lease.capture == snapshots);
    snapshot_allowed = 0;
    resolve_draw(&ex, &p, 0, 1);
    assert(!slots[2].lease.capture);

    position.ordinal = 10;
    next_write = (RcRegistryPosition){1, 10};
    reset_calls();
    resolve_draw(&ex, &p, 0, 1);
    assert(calls[VK_BR_TEXTURE] && p.changed_sets == 2 && slots[3].texture.image == (VkImage)(uintptr_t)9);
    next_write = (RcRegistryPosition){0};
    samplers++;
    resolve_draw(&ex, &p, 0, 1);
    assert(p.changed_sets == 2 && desc[3].image.sampler == (VkSampler)(uintptr_t)samplers);
    mapping++;
    ex.nfbl = 1;
    ex.fbl_img[0] = (VkImage)(uintptr_t)8;
    resolve_draw(&ex, &p, 0, 1);
    assert(desc[3].image.imageLayout == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT);
    deferred = 1;
    resolve_draw(&ex, &p, 0, 1);
    assert(!p.set[1].group[VK_BR_GROUP_TEXTURE].sealed && stable_hits == 1);
    deferred = 0;
    ex.nfbl = 0;
    resolve_draw(&ex, &p, 0, 1);
    reset_calls();
    resolve_draw(&ex, &p, 0, 0);
    assert(calls[VK_BR_SUPPORT] && stable_hits == 1);

    texture.exact = 1;
    VkBindRecipe *exact = vk_bind_recipe_create(&info, 0);
    assert(exact && !exact->only_reads);
    free(exact);
    info.tpl[1] = VK_NULL_HANDLE;
    VkBindRecipe *untemplated = vk_bind_recipe_create(&info, 0);
    assert(untemplated && untemplated->need_w);
    free(untemplated);
    info.tpl[1] = (VkDescriptorUpdateTemplate)(uintptr_t)2;
    GfxShaderRes writable = {.flags = 1};
    bindings[1].res = &writable;
    bindings[1].kind = GFX_RES_SSBO;
    bindings[1].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    texture.exact = 0;
    VkBindRecipe *ordered = vk_bind_recipe_create(&info, 0);
    assert(ordered && !ordered->only_reads);
    memset(desc, 0, sizeof desc);
    memset(slots, 0, sizeof slots);
    p = (PreparedBindings){.recipe = ordered, .slot = slots, .desc = desc};
    resolve_draw(&ex, &p, 0, 1);
    resolve_draw(&ex, &p, 0, 1);
    assert(writes == 2 && stable_hits == 1);
    free(ordered);
    free(recipe);
    free(cx);
    puts("prepared read-only: ordinary recipe, oracle, census, support/c0, dirty input, snapshot and texture invalidation, deferred and ordered fallbacks passed");
}
static void check_local_buffers(void) {
    DrawCtx *cx = calloc(1, sizeof *cx);
    assert(cx);
    GfxShaderRes writable = {.flags = 1}, object = {.slot = 3}, shared = {.slot = 4}, texture = {.slot = 1};
    VkPipeBinding bindings[] = {
        {.binding = 0, .stage = GFX_STAGE_VS, .kind = VK_PIPE_SUPPORT, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
        {.binding = 1, .stage = GFX_STAGE_VS, .kind = GFX_RES_SSBO, .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .res = &writable},
        {.binding = 2, .stage = GFX_STAGE_VS, .kind = GFX_RES_UBO, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .res = &object},
        {.binding = 3, .stage = GFX_STAGE_VS, .kind = GFX_RES_UBO, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .res = &shared},
        {.binding = 0, .stage = GFX_STAGE_FS, .kind = GFX_RES_TEX, .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .res = &texture, .set = 1},
    };
    VkPipeInfo info = {.bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS, .n_sets = 2, .n_bindings = 5, .bindings = bindings,
        .tpl = {(VkDescriptorUpdateTemplate)(uintptr_t)1, (VkDescriptorUpdateTemplate)(uintptr_t)2}};
    VkBindRecipe *recipe = vk_bind_recipe_create(&info, 0);
    assert(recipe && recipe->sets[0].local_buffers && !recipe->sets[1].local_buffers);
    VkDescSlot desc[5] = {0}, expected[5];
    PreparedSlot slots[5] = {0};
    PreparedBindings p = {.recipe = recipe, .slot = slots, .desc = desc};
    VkExec ex = {.dc = cx, .pass_w = 800, .pass_h = 600};
    ex.ubo[0][0] = (p_bind_buf){.addr = 0x1000, .size = 32};
    ex.ubo[0][1] = (p_bind_buf){.addr = 0x2000, .size = 64};
    ex.tex[1][1] = 1;
    prepared_resolve(&ex, &p, 0, 1);
    assert(writes == 1 && census == 96 && !p.set[0].group[VK_BR_GROUP_BUFFER].sealed);
    assert(p.set[1].group[VK_BR_GROUP_TEXTURE].sealed && cx->prep_stats.proof_descriptors == 1);
    assert(cx->prep_residency.local_groups == 1 && cx->prep_residency.local_slots == 2 &&
           !cx->prep_residency.local_hits);
    memcpy(expected, desc, sizeof desc);
    reset_calls();
    rt_trace = RT_TRACE_PERF;
    cx->prep_local_sample = 255;
    prepared_resolve(&ex, &p, 0, 1);
    assert(!memcmp(desc, expected, sizeof desc) && !p.changed_sets);
    assert(writes == 2 && census == 96 && !calls[VK_BR_UBO]);
    assert(cx->prep_residency.local_groups == 2 && cx->prep_residency.local_hits == 2);
    assert(cx->prep_residency.local_samples == 1 && cx->prep_residency.local_ns == 1);

    ex.ubo[0][0].addr = 0x3000;
    cx->prep_dirty[VK_BR_GROUP_BUFFER] = 1;
    reset_calls();
    uint64_t old_proof_visits = cx->prep_stats.proof_descriptors;
    prepared_resolve(&ex, &p, 0, 1);
    assert(writes == 3 && census == 96 && calls[VK_BR_UBO] == 1 && p.changed_sets == 1);
    assert(desc[2].buffer.offset == 0x3000 && desc[3].buffer.offset == 0x2000);
    assert(cx->prep_residency.local_dirty == 1 && cx->prep_residency.local_hits == 3);
    assert(cx->prep_stats.proof_descriptors == old_proof_visits && !p.set[0].group[VK_BR_GROUP_BUFFER].sealed);

    drop_on_write = 1;
    reset_calls();
    prepared_resolve(&ex, &p, 0, 1);
    assert(writes == 4 && calls[VK_BR_UBO] == 2 && p.changed_sets == 1);
    assert(desc[2].buffer.buffer == (VkBuffer)(uintptr_t)5 && desc[3].buffer.buffer == (VkBuffer)(uintptr_t)5);
    assert(cx->prep_residency.local_hits == 3);
    drop_on_write = 0;
    reset_calls();
    prepared_resolve(&ex, &p, 1, 1);
    assert(writes == 5 && calls[VK_BR_UBO] == 2 && !p.changed_sets);
    assert(p.set[0].group[VK_BR_GROUP_BUFFER].sealed && cx->prep_residency.local_groups == 4);
    reset_calls();
    prepared_resolve(&ex, &p, 0, 0);
    assert(writes == 6 && !calls[VK_BR_UBO] && census == 96 && cx->prep_residency.local_groups == 4);

    bindings[3].count = 2;
    VkBindRecipe *array = vk_bind_recipe_create(&info, 0);
    assert(array && !array->sets[0].local_buffers);
    free(array);
    free(recipe);
    free(cx);
    puts("prepared local buffers: split groups, unchanged and changed bindings, writer ordering, lease invalidation, census, sampling and check fallback passed");
}
int main(void) {
    check_read_only();
    snapshot_allowed = 1;
    position = (RcRegistryPosition){1, 2};
    next_write = (RcRegistryPosition){1, 10};
    writes = 0;
    reset_calls();
    check_local_buffers();
    return 0;
}
