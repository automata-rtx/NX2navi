// Production cache decisions and traversal are extracted unchanged. Resource resolution and the snapshot proof
// service are controlled fakes here; usnap_lease_check exercises the actual publication protocol separately.
#include "prepared_state_under_test.h"
#undef calloc
#include <assert.h>

static uint64_t test_mem = 10, test_snap = 20, test_capture = 30, test_drop, test_epoch = 100, test_serial = 1;
static uint32_t test_textures = 40, test_texture_epoch = 50, test_samplers = 60;
static int test_td = 1, test_token_ok = 1, test_fail_alloc, test_mutate_ordered;
static int test_snapshots, test_fail_proof_end, test_deferred;
static unsigned test_allocs, test_begins, test_executed[VK_BR_MAX_BINDINGS], test_sequence[256], test_nsequence;
static uint64_t test_counted;
VkExecFrame vk_exec_frame;
const VkTexImage *vk_dlaa_swap_img;

uint64_t vk_mem_gen(void) { return test_mem; }
uint64_t vk_usnap_gen(void) { return test_snap; }
uint64_t vk_usnap_capture(void) { return test_capture; }
uint32_t vk_texture_slots_gen(void) { return test_textures; }
uint32_t vk_texture_epoch(void) { return test_texture_epoch; }
uint32_t vk_sampler_gen(void) { return test_samplers; }
int vk_texture_deferred(void) { return test_deferred; }
int vk_usnap_lease_valid(const VkUsnapLease *lease) {
    return lease->capture && lease->capture == test_capture && (!test_drop || test_drop > test_epoch);
}
void vk_usnap_proof_begin(VkUsnapProof *p) {
    memset(p, 0, sizeof *p);
    p->capture = test_capture, p->epoch = test_epoch, p->serial = test_serial, p->building = !!test_capture;
    test_begins++;
}
int vk_usnap_proof_add(VkUsnapProof *p, const VkUsnapLease *lease) {
    if (!p->building || !vk_usnap_lease_valid(lease)) return p->building = 0;
    if (test_drop && (!p->horizon || test_drop < p->horizon)) p->horizon = test_drop;
    p->buckets |= 1;
    return 1;
}
int vk_usnap_proof_end(VkUsnapProof *p) {
    p->sealed = p->building && p->capture == test_capture && p->epoch == test_epoch && p->serial == test_serial;
    if (test_fail_proof_end) test_fail_proof_end--, p->sealed = 0;
    p->building = 0;
    return p->sealed;
}
int vk_usnap_proof_valid(VkUsnapProof *p) {
    return p->sealed && p->capture == test_capture && p->serial == test_serial &&
           (!p->horizon || test_epoch < p->horizon);
}
int vk_usnap_proof_inherit(VkUsnapProof *p, const VkUsnapProof *prior) {
    VkUsnapProof copy = *prior;
    if (!p->building || p->capture != prior->capture || p->epoch != test_epoch ||
        !vk_usnap_proof_valid(&copy) || copy.serial != p->serial) return p->building = 0;
    p->buckets |= prior->buckets;
    if (prior->horizon && (!p->horizon || prior->horizon < p->horizon)) p->horizon = prior->horizon;
    return 1;
}
void rt_fatal(const char *fmt, ...) { (void)fmt; abort(); }
void rt_log(const char *fmt, ...) { (void)fmt; }
static int td_mode(void) { return test_td; }
static int slot_still(uint32_t *gen, uint64_t token, uint64_t handle, uint32_t current) {
    if (!test_token_ok || token != handle + 100) return 0;
    *gen = current;
    return 1;
}
static void count_use(DrawCtx *cx, int cls, int use, uint64_t n) {
    (void)cx; assert(cls == VK_MCLS_HOST_CACHED && use == VK_MUSE_UBO); test_counted += n;
}
static void *prepared_test_calloc(size_t n, size_t size) {
    test_allocs++;
    if (test_fail_alloc) { test_fail_alloc--; return NULL; }
    return calloc(n, size);
}

static void execute_fake(VkExec *ex, const VkBindRecipeOp *op, PreparedBindings *p, int check) {
    (void)check;
    unsigned i = (unsigned)(op - p->recipe->op);
    test_executed[i]++;
    assert(test_nsequence < sizeof test_sequence / sizeof *test_sequence);
    test_sequence[test_nsequence++] = i;
    if (!op->stable) {
        if (test_mutate_ordered) test_mem++;
        return;
    }
    for (uint32_t k = 0; k < op->count; k++) {
        uint32_t j = op->first + k;
        PreparedSlot *slot = &p->slot[j];
        const p_bind_buf *b = prepared_buffer(ex, &p->recipe->input[j]);
        VkDescSlot before = p->desc[j];
        int hit = op->kind == VK_BR_TEXTURE ? prepared_texture_valid(ex, &p->recipe->input[j], slot, &p->desc[j]) :
                  op->kind != VK_BR_TEXEL && prepared_buffer_valid(ex, &p->recipe->input[j], slot);
        if (hit && !check) {
            if (slot->count.has) count_use(ex->dc, slot->count.cls, slot->count.use, slot->count.n);
            continue;
        }
        prepared_refresh_record(p, op, j);
        if (op->kind == VK_BR_TEXEL) p->desc[j].view = (VkBufferView)(uintptr_t)99;
        else if (op->kind == VK_BR_TEXTURE) {
            uint64_t handle = prepared_handle(ex, &p->recipe->input[j]);
            slot->texture = (TexMemo){.valid = 1, .h = handle, .tok = handle + 100,
                .ep = test_texture_epoch, .sg = test_samplers, .gen = test_textures,
                .image = (VkImage)(uintptr_t)8,
                .out = {(VkSampler)(uintptr_t)2, (VkImageView)(uintptr_t)3, VK_IMAGE_LAYOUT_GENERAL}};
            p->desc[j].image = slot->texture.out;
            p->desc[j].w[2] = (uint32_t)VK_IMAGE_LAYOUT_GENERAL;
        }
        else {
            assert(b);
            slot->input[0] = b->addr, slot->input[1] = b->size;
            slot->valid = 1, slot->mem_gen = test_mem, slot->snap_gen = test_snap;
            memset(&slot->lease, 0, sizeof slot->lease);
            if (test_snapshots) slot->lease.capture = test_capture;
            slot->count = (PbCount){.cls = VK_MCLS_HOST_CACHED, .use = VK_MUSE_UBO, .n = b->size, .has = 1};
            p->desc[j].buffer = (VkDescriptorBufferInfo){(VkBuffer)(uintptr_t)1, b->addr, b->size};
            count_use(ex->dc, slot->count.cls, slot->count.use, slot->count.n);
        }
        prepared_changed(p, op, j, &before);
    }
}
static void prepared_support(VkExec *ex, const VkBindRecipeOp *op, PreparedBindings *p, int check) { execute_fake(ex, op, p, check); }
static void prepared_uniforms(VkExec *ex, const VkBindRecipeOp *op, PreparedBindings *p, int check) { execute_fake(ex, op, p, check); }
static void prepared_storage(VkExec *ex, const VkBindRecipeOp *op, PreparedBindings *p, int check) { execute_fake(ex, op, p, check); }
static void prepared_images(VkExec *ex, const VkBindRecipeOp *op, PreparedBindings *p, int check) { execute_fake(ex, op, p, check); }
static void prepared_texels(VkExec *ex, const VkBindRecipeOp *op, PreparedBindings *p, int check) { execute_fake(ex, op, p, check); }

static DrawCtx *context_new(void) { DrawCtx *cx = calloc(1, sizeof *cx); assert(cx); return cx; }
static void context_free(DrawCtx *cx) {
    for (unsigned i = 0; i < PREP_N; i++) prepared_evict(cx, &cx->prep[i]);
    assert(!cx->prep_bytes);
    if (dc == cx) dc = &dc_main;
    free(cx);
}
static void reset_observations(void) {
    memset(test_executed, 0, sizeof test_executed);
    test_counted = 0, test_nsequence = 0, test_begins = 0;
}
static VkPipeBinding uniform_binding(unsigned binding, GfxShaderRes *resource) {
    return (VkPipeBinding){.binding = binding, .kind = GFX_RES_UBO, .stage = GFX_STAGE_VS,
                          .res = resource, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
}

static void lifetimes_and_watchers(void) {
    DrawCtx *cx = context_new(), *other = context_new();
    VkExec ex = {.dc = cx, .cb = (VkCommandBuffer)(uintptr_t)1, .fence = 1};
    GfxShaderRes resource = {.slot = 3};
    VkPipeBinding binding = uniform_binding(0, &resource);
    VkPipeInfo info = {.n_bindings = 1, .bindings = &binding};
    VkBindRecipe *recipe = vk_bind_recipe_create(&info, 0);
    assert(recipe);
    PreparedBindings *p = prepared_instance(&ex, recipe);
    uint32_t bit = 1u << (p->index * 2);
    assert(cx->prep_ubo[0][0] == bit && !other->prep_ubo[0][0]);
    assert(!prepared_watch(cx, (uint32_t)offsetof(VkExec, ubo) + 1));
    ex.ubo[0][0] = (p_bind_buf){.addr = 4096, .size = 256};
    prepared_resolve(&ex, p, 0);
    assert(p->set[0].group[VK_BR_GROUP_BUFFER].sealed && prepared_group_valid(&ex, &p->set[0].group[VK_BR_GROUP_BUFFER]));
    reset_observations();
    prepared_resolve(&ex, p, 0);
    assert(!test_executed[0] && !test_begins && test_counted == 256);
    dc = other; // adoption must use the explicit owner even while TLS still refers to a different context
    vk_exec_draw_state_adopted(&ex);
    assert(cx->prep_dirty[0] == UINT32_MAX && cx->prep_dirty[1] == UINT32_MAX && other->prep_dirty[0] == 0 && other->prep_dirty[1] == 0);
    prepared_resolve(&ex, p, 0);
    assert(test_executed[0] == 1);
    p->set[0].allocated = (VkDescriptorSet)(uintptr_t)7;
    dc = cx;
    vk_exec_draw_new_cb();
    ex.cb = (VkCommandBuffer)(uintptr_t)2;
    assert(prepared_instance(&ex, recipe) == p && p->slot[0].valid && p->set[0].allocated);
    test_capture++;
    assert(!prepared_instance(&ex, recipe)->slot[0].valid && !p->set[0].allocated && !p->set[0].group[VK_BR_GROUP_BUFFER].sealed);
    prepared_resolve(&ex, p, 0);
    ex.fence++;
    assert(!prepared_instance(&ex, recipe)->slot[0].valid);
    prepared_evict(cx, p);
    assert(!cx->prep_ubo[0][0] && !cx->prep_bytes);
    context_free(cx), context_free(other), free(recipe);

    uint64_t handles[128] = {0};
    uint32_t watches[128] = {0};
    watches[3] = 4, watches[4] = 8;
    p_bind_handles bind = {.stage = 0, .first = 3, .n = 2, .h = {11, 22}};
    assert(bind_handles(handles, 128, &bind, watches) == 12);
    assert(!bind_handles(handles, 128, &bind, watches));
    bind.h[1]++;
    assert(bind_handles(handles, 128, &bind, watches) == 8);
    bind.first = INT32_MAX;
    assert(!bind_handles(handles, 128, &bind, watches));
}

static void ordered_and_partial_sets(void) {
    DrawCtx *cx = context_new();
    VkExec ex = {.dc = cx, .fence = 10};
    GfxShaderRes u0 = {.slot = 3}, u1 = {.slot = 4};
    VkPipeBinding bindings[] = {uniform_binding(0, &u0),
        {.binding = 1, .kind = VK_PIPE_SUPPORT, .stage = GFX_STAGE_VS, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
        uniform_binding(2, &u1)};
    VkPipeInfo info = {.n_bindings = 3, .bindings = bindings};
    VkBindRecipe *recipe = vk_bind_recipe_create(&info, 0);
    PreparedBindings *p = prepared_instance(&ex, recipe);
    ex.ubo[0][0] = (p_bind_buf){.addr = 4096, .size = 128};
    ex.ubo[0][1] = (p_bind_buf){.addr = 8192, .size = 256};
    reset_observations();
    prepared_resolve(&ex, p, 0);
    assert(test_nsequence == 3 && test_sequence[0] == 0 && test_sequence[1] == 1 && test_sequence[2] == 2);
    assert(p->set[0].group[VK_BR_GROUP_BUFFER].sealed);
    reset_observations();
    prepared_resolve(&ex, p, 0);
    assert(test_nsequence == 1 && test_sequence[0] == 1 && test_counted == 384 && !test_begins);
    reset_observations();
    test_mutate_ordered = 1;
    prepared_resolve(&ex, p, 0);
    assert(!test_executed[0] && test_executed[1] == 1 && test_executed[2] == 1);
    assert(test_counted == 384 && !p->set[0].group[VK_BR_GROUP_BUFFER].sealed); // earlier cached live range was invalidated mid-set
    test_mutate_ordered = 0;
    reset_observations();
    prepared_resolve(&ex, p, 0);
    assert(test_executed[0] == 1 && test_executed[2] == 1 && p->set[0].group[VK_BR_GROUP_BUFFER].sealed);
    reset_observations();
    prepared_resolve(&ex, p, 1);
    assert(test_nsequence == 3 && test_counted == 384 && p->set[0].group[VK_BR_GROUP_BUFFER].sealed);
    context_free(cx), free(recipe);
}

static void proofs_and_texture_sealing(void) {
    DrawCtx *cx = context_new();
    VkExec ex = {.dc = cx, .fence = 20};
    GfxShaderRes uniform = {.slot = 3};
    VkPipeBinding binding = uniform_binding(0, &uniform);
    VkPipeInfo info = {.n_bindings = 1, .bindings = &binding};
    VkBindRecipe *recipe = vk_bind_recipe_create(&info, 0);
    PreparedBindings *p = prepared_instance(&ex, recipe);
    ex.ubo[0][0] = (p_bind_buf){.addr = 4096, .size = 256};
    prepared_resolve(&ex, p, 0);
    PreparedSlot *slot = &p->slot[0];
    slot->lease = (VkUsnapLease){.capture = test_capture, .addr = 4096, .size = 256, .align = 16};
    test_drop = test_epoch + 1;
    PreparedStamp stamp = prepared_stamp(&ex, VK_BR_GROUP_BUFFER);
    VkUsnapProof proof;
    vk_usnap_proof_begin(&proof);
    prepared_seal(&ex, p, 0, VK_BR_GROUP_BUFFER, &stamp, &proof);
    assert(p->set[0].group[VK_BR_GROUP_BUFFER].sealed && p->snapshot_count[0] == 1 && prepared_group_valid(&ex, &p->set[0].group[VK_BR_GROUP_BUFFER]));
    test_mem++, test_snap++; // an unrelated live-resource invalidation cannot discard a valid captured lease
    assert(prepared_group_valid(&ex, &p->set[0].group[VK_BR_GROUP_BUFFER]));
    test_epoch++;
    assert(!prepared_group_valid(&ex, &p->set[0].group[VK_BR_GROUP_BUFFER]));
    test_drop = 0;
    prepared_evict(cx, p);
    free(recipe);

    GfxShaderRes texture = {.slot = 3};
    binding = (VkPipeBinding){.kind = GFX_RES_TEX, .stage = GFX_STAGE_VS, .res = &texture,
                             .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
    recipe = vk_bind_recipe_create(&info, 0);
    p = prepared_instance(&ex, recipe), slot = &p->slot[0];
    ex.tex[0][3] = 17;
    slot->texture = (TexMemo){.valid = 1, .h = 17, .tok = 117, .ep = test_texture_epoch,
        .sg = test_samplers, .gen = test_textures, .image = (VkImage)(uintptr_t)8,
        .out = {(VkSampler)(uintptr_t)2, (VkImageView)(uintptr_t)3, VK_IMAGE_LAYOUT_GENERAL}};
    p->desc[0].image = slot->texture.out;
    p->desc[0].w[2] = (uint32_t)VK_IMAGE_LAYOUT_GENERAL;
    stamp = prepared_stamp(&ex, VK_BR_GROUP_TEXTURE); vk_usnap_proof_begin(&proof); prepared_seal(&ex, p, 0, VK_BR_GROUP_TEXTURE, &stamp, &proof);
    assert(p->set[0].group[VK_BR_GROUP_TEXTURE].sealed && prepared_group_valid(&ex, &p->set[0].group[VK_BR_GROUP_TEXTURE]));
    test_samplers++;
    assert(!prepared_group_valid(&ex, &p->set[0].group[VK_BR_GROUP_TEXTURE]));
    stamp = prepared_stamp(&ex, VK_BR_GROUP_TEXTURE); vk_usnap_proof_begin(&proof); prepared_seal(&ex, p, 0, VK_BR_GROUP_TEXTURE, &stamp, &proof);
    assert(!p->set[0].group[VK_BR_GROUP_TEXTURE].sealed); // unchanged construction stamps do not bless an old sampler memo
    test_samplers--; test_token_ok = 0;
    stamp = prepared_stamp(&ex, VK_BR_GROUP_TEXTURE); vk_usnap_proof_begin(&proof); prepared_seal(&ex, p, 0, VK_BR_GROUP_TEXTURE, &stamp, &proof);
    assert(!p->set[0].group[VK_BR_GROUP_TEXTURE].sealed);
    test_token_ok = 1;
    ex.nfbl = 1, ex.fbl_img[0] = slot->texture.image;
    assert(!prepared_texture_valid(&ex, &recipe->input[0], slot, &p->desc[0]));
    p->desc[0].w[2] = (uint32_t)VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
    assert(prepared_texture_valid(&ex, &recipe->input[0], slot, &p->desc[0]));
    stamp = prepared_stamp(&ex, VK_BR_GROUP_TEXTURE); vk_usnap_proof_begin(&proof); prepared_seal(&ex, p, 0, VK_BR_GROUP_TEXTURE, &stamp, &proof);
    assert(p->set[0].group[VK_BR_GROUP_TEXTURE].sealed);
    twin_dispatch = 1;
    assert(!prepared_group_valid(&ex, &p->set[0].group[VK_BR_GROUP_TEXTURE]));
    twin_dispatch = 0; cx->mo_ovr_on = 1;
    assert(!prepared_group_valid(&ex, &p->set[0].group[VK_BR_GROUP_TEXTURE]));
    cx->mo_ovr_on = 0;
    context_free(cx), free(recipe);
}

static void mixed_set_groups_and_texel_scratch(void) {
    DrawCtx *cx = context_new();
    VkExec ex = {.dc = cx, .fence = 25};
    GfxShaderRes uniform = {.slot = 3}, texture = {.slot = 7};
    VkPipeBinding bindings[] = {uniform_binding(0, &uniform),
        {.binding = 1, .kind = GFX_RES_TEX, .stage = GFX_STAGE_VS, .res = &texture,
         .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
        {.binding = 2, .kind = GFX_RES_TEX, .stage = GFX_STAGE_VS, .res = &texture,
         .type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER}};
    VkPipeInfo info = {.n_bindings = 3, .bindings = bindings};
    VkBindRecipe *recipe = vk_bind_recipe_create(&info, 0);
    assert(recipe && recipe->need_w && recipe->sets[0].stable_groups == 3);
    PreparedBindings *p = prepared_instance(&ex, recipe);
    ex.ubo[0][0] = (p_bind_buf){.addr = 4096, .size = 128};
    ex.tex[0][7] = 17;
    prepared_resolve(&ex, p, 0);
    assert(p->set[0].group[VK_BR_GROUP_BUFFER].sealed && p->set[0].group[VK_BR_GROUP_TEXTURE].sealed);
    reset_observations();
    ex.ubo[0][0].addr += 256;
    cx->prep_dirty[VK_BR_GROUP_BUFFER] |= cx->prep_ubo[0][0];
    prepared_resolve(&ex, p, 0);
    assert(test_executed[0] == 1 && test_executed[1] == 0 && test_counted == 128);
    assert(p->desc[0].buffer.offset == ex.ubo[0][0].addr && p->changed_sets == 1);
    reset_observations();
    test_samplers++;
    prepared_resolve(&ex, p, 0);
    assert(test_executed[0] == 0 && test_executed[1] == 1 && test_counted == 128);
    reset_observations();
    cx->bind_bv[2] = (VkBufferView)(uintptr_t)12345;
    prepared_resolve(&ex, p, 0);
    assert(!test_nsequence && !test_begins && cx->bind_bv[2] == p->desc[2].view);
    assert(cx->bind_w[2].pTexelBufferView == &cx->bind_bv[2]);
    context_free(cx), free(recipe);
}

static void eviction_failure_packets_and_stats(void) {
    DrawCtx *cx = context_new();
    VkExec ex = {.dc = cx, .fence = 30};
    enum { N = 80 };
    VkPipeInfo infos[N];
    VkBindRecipe *recipes[N];
    GfxShaderRes u = {.slot = 3};
    VkPipeBinding b = uniform_binding(0, &u);
    // Large arrays exercise the allocation bound even when the associative buckets differ.
    b.count = VK_BR_MAX_DESC;
    for (unsigned i = 0; i < N; i++) {
        infos[i] = (VkPipeInfo){.n_bindings = 1, .bindings = &b};
        recipes[i] = vk_bind_recipe_create(&infos[i], 0);
        assert(recipes[i] && prepared_instance(&ex, recipes[i]));
        assert(cx->prep_bytes <= PREP_BYTES_LIMIT);
        uint32_t expected = 0;
        for (unsigned j = 0; j < PREP_N; j++) if (cx->prep[j].recipe) expected |= 1u << (2 * j);
        assert(cx->prep_ubo[0][0] == expected); // eviction unregisters old masks before slot reuse
    }
    context_free(cx);
    for (unsigned i = 0; i < N; i++) free(recipes[i]);
    cx = context_new(); ex.dc = cx; b.count = 1;
    infos[0] = (VkPipeInfo){.n_bindings = 1, .bindings = &b};
    recipes[0] = vk_bind_recipe_create(&infos[0], 0);
    test_fail_alloc = 1;
    assert(!prepared_instance(&ex, recipes[0]) && !cx->prep_bytes && !cx->prep_ubo[0][0]);
    unsigned attempts = test_allocs;
    assert(!prepared_instance(&ex, recipes[0]) && test_allocs == attempts);
    ex.fence++;
    PreparedBindings *p = prepared_instance(&ex, recipes[0]);
    assert(p);
    DescriptorPacket *packet = malloc(sizeof *packet + sizeof(VkDescSlot));
    packet->bytes = sizeof(VkDescSlot), packet->data[0] = p->desc[0];
    assert(descriptor_packet_equal(packet, p->desc, sizeof(VkDescSlot)));
    p->desc[0].buffer.offset++;
    assert(!descriptor_packet_equal(packet, p->desc, sizeof(VkDescSlot)));
    cx->B.descriptors[0].push_packet[0] = packet;
    cx->B.descriptors[1].push_packet[0] = packet;
    cx->B.descriptors[1].pushed[0] = 1;
    compute_bindings_disturbed(cx);
    assert(!cx->B.descriptors[1].pushed[0] && cx->B.descriptors[0].push_packet[0] == packet);
    // Local accumulation never writes concurrently to the plain frame fields. Collection transfers each total once.
    dc = cx; vk_exec_draw_prepared_stats_collect();
    memset(&vk_exec_frame, 0, sizeof vk_exec_frame);
    cx->prep_stats.builds = 7, cx->prep_stats.reused = 123;
    vk_exec_draw_prepared_stats_flush(&ex);
    assert(!cx->prep_stats.builds && !vk_exec_frame.prep_builds);
    vk_exec_draw_prepared_stats_collect();
    assert(vk_exec_frame.prep_builds == 7 && vk_exec_frame.prep_reused == 123);
    vk_exec_draw_prepared_stats_collect();
    assert(vk_exec_frame.prep_builds == 7);
    free(packet); context_free(cx); free(recipes[0]);
}

static void defer_changed_descriptor(VkExec *ex, const VkBindRecipeOp *op, PreparedBindings *p, int check) {
    (void)ex; (void)check;
    p->desc[op->first].w[1]++;
    test_deferred = 1;
}

static void incremental_group_renewal(void) {
    DrawCtx *cx = context_new();
    VkExec ex = {.dc = cx, .fence = 70};
    enum { N = 8 };
    GfxShaderRes resources[N]; VkPipeBinding bindings[N];
    for (unsigned i=0;i<N;i++) {
        resources[i]=(GfxShaderRes){.slot=(int)i+3}; bindings[i]=uniform_binding(i,&resources[i]);
        ex.ubo[0][i]=(p_bind_buf){.addr=4096+i*256,.size=128};
    }
    VkPipeInfo info={.n_bindings=N,.bindings=bindings};
    VkBindRecipe *recipe=vk_bind_recipe_create(&info,0);
    assert(recipe);
    PreparedBindings *p=prepared_instance(&ex,recipe);
    prepared_resolve(&ex,p,0);
    uint64_t visits=cx->prep_stats.proof_descriptors;
    ex.ubo[0][3].addr+=4096; ex.ubo[0][3].size=256;
    cx->prep_dirty[VK_BR_GROUP_BUFFER] |= cx->prep_ubo[0][3];
    reset_observations(); prepared_resolve(&ex,p,0);
    assert(p->set[0].group[VK_BR_GROUP_BUFFER].sealed);
    assert(cx->prep_stats.proof_descriptors-visits==1);
    assert(test_counted==(N+1)*128);
    reset_observations(); prepared_resolve(&ex,p,0);
    assert(!test_nsequence && test_counted==(N+1)*128);
    // Global memory changes reject renewal even though the final addresses did not change.
    visits=cx->prep_stats.proof_descriptors; test_mem++;
    prepared_resolve(&ex,p,0);
    assert(cx->prep_stats.proof_descriptors-visits==N);
    // Adopting identical state dirties the inputs, but the old valid resources need no second descriptor walk.
    vk_exec_draw_state_adopted(&ex); visits=cx->prep_stats.proof_descriptors;
    prepared_resolve(&ex,p,0);
    assert(cx->prep_stats.proof_descriptors==visits && p->set[0].group[VK_BR_GROUP_BUFFER].sealed);
    prepared_op_check(&ex, &p->recipe->op[0], p, defer_changed_descriptor);
    assert(test_deferred && !p->set[0].group[VK_BR_GROUP_BUFFER].sealed);
    prepared_resolve(&ex,p,1);
    assert(!p->set[0].group[VK_BR_GROUP_BUFFER].sealed);
    test_deferred=0;
    prepared_resolve(&ex,p,1);
    assert(p->set[0].group[VK_BR_GROUP_BUFFER].sealed);
    context_free(cx); free(recipe);

    // A changed snapshot binding extends the old proof under the fresh publication bracket.
    cx=context_new(); ex.dc=cx; ex.fence++; test_snapshots=1; test_drop=0;
    recipe=vk_bind_recipe_create(&info,0); p=prepared_instance(&ex,recipe);
    prepared_resolve(&ex,p,0);
    assert(p->set[0].group[VK_BR_GROUP_BUFFER].flags & PREP_SNAPSHOT);
    visits=cx->prep_stats.proof_descriptors;
    ex.ubo[0][5].addr+=4096; cx->prep_dirty[VK_BR_GROUP_BUFFER]|=cx->prep_ubo[0][5];
    prepared_resolve(&ex,p,0);
    assert(p->set[0].group[VK_BR_GROUP_BUFFER].sealed && cx->prep_stats.proof_descriptors-visits==1);
    for (unsigned i=0;i<N;i++) assert(p->snapshot_count[i]==1);
    // Renewal edits two contributions before its closing bracket fails. The full fallback must rebuild counts
    // from scratch, including both snapshot-to-live transitions, and publish no successful renewal statistic.
    uint64_t renewals=cx->prep_stats.renewals, renewed=cx->prep_stats.renewed_descriptors;
    visits=cx->prep_stats.proof_descriptors; test_snapshots=0; test_fail_proof_end=1;
    ex.ubo[0][2].addr+=4096; ex.ubo[0][2].size+=128; ex.ubo[0][5].addr+=4096;
    cx->prep_dirty[VK_BR_GROUP_BUFFER]|=cx->prep_ubo[0][2] | cx->prep_ubo[0][5];
    prepared_resolve(&ex,p,0);
    assert(!test_fail_proof_end && p->set[0].group[VK_BR_GROUP_BUFFER].sealed);
    assert(cx->prep_stats.proof_descriptors-visits==N+2);
    assert(cx->prep_stats.renewals==renewals && cx->prep_stats.renewed_descriptors==renewed);
    for (unsigned i=0;i<N;i++) assert(p->snapshot_count[i]==(i!=2 && i!=5));
    reset_observations(); prepared_resolve(&ex,p,0);
    uint64_t expected_count=0; for (unsigned i=0;i<N;i++) expected_count+=ex.ubo[0][i].size;
    assert(!test_nsequence && test_counted==expected_count);
    // Moving one live contribution back into the snapshot proof updates the next all-skipped draw as well.
    test_snapshots=1; visits=cx->prep_stats.proof_descriptors;
    ex.ubo[0][2].addr+=4096; cx->prep_dirty[VK_BR_GROUP_BUFFER]|=cx->prep_ubo[0][2];
    prepared_resolve(&ex,p,0);
    assert(p->set[0].group[VK_BR_GROUP_BUFFER].sealed && cx->prep_stats.proof_descriptors-visits==1);
    assert(cx->prep_stats.renewals==renewals+1 && cx->prep_stats.renewed_descriptors==renewed+1);
    for (unsigned i=0;i<N;i++) assert(p->snapshot_count[i]==(i!=5));
    reset_observations(); prepared_resolve(&ex,p,0);
    assert(!test_nsequence && test_counted==expected_count);
    test_drop=test_epoch; test_serial++;
    prepared_resolve(&ex,p,0);
    assert(!p->set[0].group[VK_BR_GROUP_BUFFER].sealed);
    test_drop=0; test_snapshots=0; context_free(cx); free(recipe);
}

int main(void) {
    lifetimes_and_watchers();
    ordered_and_partial_sets();
    proofs_and_texture_sealing();
    mixed_set_groups_and_texel_scratch();
    eviction_failure_packets_and_stats();
    incremental_group_renewal();
    puts("prepared_bindings: dirty sets, ordered invalidation, proof sealing, lifetime, bounded eviction and accounting passed");
    return 0;
}
