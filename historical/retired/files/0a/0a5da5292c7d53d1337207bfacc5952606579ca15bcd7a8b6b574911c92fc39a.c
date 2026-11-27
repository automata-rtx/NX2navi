#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform/platform.h"
#include "resource_core_vma.h"
#include "resource_host_write.h"
#include "vk_bind_recipe.h"
#include "vk_gpa.h"
#include "vk_texture_lifetime.h"

#define RWT_COMPLETION(...)
#define RWT_CHAIN(...)
#include "graphics_payload_types_under_test.h"

typedef struct DrawCtx {
    CbRes *res;
    uint64_t res_fence, prep_incarnation;
    int mfb_stage;
    struct {
        int sup_valid;
        float sup_in[3];
        uint8_t support[SUPPORT_BYTES];
        VkBuffer sup_buf;
        VkDeviceSize sup_off;
    } B;
} DrawCtx;
static _Thread_local DrawCtx *dc;
static _Thread_local VkExecGraphicsScratch *graphics_payload_current, *graphics_payload_bound;

static VkCtx context;
volatile int32_t vk_lost;
static uint64_t done, handed;
static int stopping, refuse, stop_during_create;

VkCtx *vk_ctx(void) { return &context; }
int vk_sync_stopping(void) { return stopping; }
int vk_exec_recording_failed(void) { return 0; }
uint64_t vk_sync_fence_done(void) { return done; }
uint64_t vk_sync_handed_fence(void) { return handed; }

static PlatMutex *held_lock;
void plat_mutex_lock(PlatMutex *lock) { assert(!held_lock); held_lock = lock; }
void plat_mutex_unlock(PlatMutex *lock) { assert(held_lock == lock); held_lock = NULL; }
void plat_cond_broadcast(PlatCond *cond) { (void)cond; }
void plat_cond_wait(PlatCond *cond, PlatMutex *lock) { (void)cond; (void)lock; abort(); }
void plat_once(PlatOnce *once, void (*fn)(void *), void *arg) {
    if (!once->state) {
        fn(arg);
        once->state = 2;
    }
}
_Noreturn void rt_fatal(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
    abort();
}

void vk_device_lost_check(VkResult result, const char *where) { (void)result; (void)where; abort(); }

static const float settings[4];
static const float *pcss_params(void) { return settings; }
static const float *shadow_spread_params(void) { return settings; }
static int c0_on(void) { return 1; }
int vk_hdr_armed(void) { return 1; }
void vk_hdr_support(float out[4]) { memcpy(out, (const float[]){120, 0, 0, 1}, 4 * sizeof(float)); }
static uint8_t *scratch(VkExec *ex, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    (void)ex; (void)size; (void)buf; (void)off;
    assert(0 && "the chosen graphics layout must use its prepared support span");
    abort();
}

static RcBudgetReclaimFn reclaimer;
static void *reclaim_context;
RcAdmissionStatus resource_core_budget_register_reclaimer(RcBudgetProducer producer, uint32_t domains,
                                                          RcBudgetReclaimFn reclaim, void *arg) {
    assert(!held_lock && !reclaimer && producer == RC_BUDGET_BUFFER && (domains & (1u << RC_BUDGET_RAM)));
    reclaimer = reclaim;
    reclaim_context = arg;
    return RC_ADMISSION_OK;
}
void resource_core_budget_progress(void) { assert(!held_lock); }

typedef struct { VkBuffer buffer; uint8_t *map; VkDeviceSize size; } Native;
static Native natives[8];
static unsigned attempts, creates, destroys;
VkResult resource_core_vma_create_buffer(const RcVmaRequest *request, VmaAllocator allocator,
        const VkBufferCreateInfo *buffer, const VmaAllocationCreateInfo *allocation,
        VkBuffer *out, VmaAllocation *owner, VmaAllocationInfo *info, RcAdmissionStatus *admission) {
    assert(!held_lock && allocator == context.vma && request->required && request->producer == RC_BUDGET_BUFFER);
    assert(!admission && request->dependency && buffer->size == CHUNK_BYTES);
    assert(buffer->usage & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    assert(allocation->flags & VMA_ALLOCATION_CREATE_MAPPED_BIT);
    assert(allocation->requiredFlags == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
    attempts++;
    if (refuse) {
        *request->dependency = (RcVmaDependency){.selected = 1, .memory_type = 0};
        request->dependency->peak.amount[RC_BUDGET_RAM] = buffer->size;
        return VK_NOT_READY;
    }
    assert(creates < sizeof natives / sizeof natives[0]);
    Native *native = &natives[creates++];
    *native = (Native){.buffer = (VkBuffer)(uintptr_t)creates, .map = malloc((size_t)buffer->size), .size = buffer->size};
    assert(native->map);
    *out = native->buffer;
    *owner = (VmaAllocation)native;
    *info = (VmaAllocationInfo){.size = native->size, .pMappedData = native->map};
    if (stop_during_create) stopping = 1;
    return VK_SUCCESS;
}
RcAdmissionStatus resource_core_vma_allocation_cost(VmaAllocation allocation, RcAdmissionVector *out) {
    const Native *native = (const Native *)allocation;
    assert(native->map);
    *out = (RcAdmissionVector){0};
    out->amount[RC_BUDGET_RAM] = native->size;
    return RC_ADMISSION_OK;
}
void resource_core_vma_destroy_buffer(VmaAllocator allocator, VkBuffer buffer, VmaAllocation allocation) {
    Native *native = (Native *)allocation;
    assert(!held_lock && allocator == context.vma && native->map && native->buffer == buffer);
    free(native->map);
    native->map = NULL;
    destroys++;
}
VKAPI_ATTR void VKAPI_CALL vkGetDeviceBufferMemoryRequirements(VkDevice device,
        const VkDeviceBufferMemoryRequirements *request, VkMemoryRequirements2 *out) {
    assert(!held_lock && device == context.device);
    out->memoryRequirements = (VkMemoryRequirements){.size = request->pCreateInfo->size,
        .alignment = 256, .memoryTypeBits = 1};
}
VKAPI_ATTR void VKAPI_CALL vmaGetAllocationInfo2(VmaAllocator allocator, VmaAllocation allocation,
                                                VmaAllocationInfo2 *info) {
    (void)allocator; (void)allocation; (void)info; abort();
}

// Unrelated completion payloads stay empty.
void vk_gpa_write_abandon(VkGpaWriteScope *scope, int may) { (void)scope; (void)may; abort(); }
void vk_gpa_write_complete(VkGpaWriteScope *scope, uint64_t fence) { (void)scope; (void)fence; abort(); }
void vk_gpa_write_cancel(VkGpaWriteScope *scope) { (void)scope; abort(); }
void resource_host_write_dispose(ResourceHostWrite *host, uint64_t fence, int may, int cpu_visible) {
    (void)host; (void)fence; (void)may; (void)cpu_visible; abort();
}
RcRegistry *rc_registry_runtime(void) { abort(); }
RcRegistryResult rc_registry_write_abandon(RcRegistry *r, RcRegistryWrite w, int may) {
    (void)r; (void)w; (void)may; abort();
}
RcRegistryResult rc_registry_write_cancel(RcRegistry *r, RcRegistryWrite w) { (void)r; (void)w; abort(); }
RcRegistryResult rc_registry_write_submit(RcRegistry *r, RcRegistryWrite w, uint64_t fence) {
    (void)r; (void)w; (void)fence; abort();
}
RcRegistryResult rc_registry_write_complete(RcRegistry *r, RcRegistryWrite w, int visible) {
    (void)r; (void)w; (void)visible; abort();
}
void vk_mem_recorded_provider_release(void *provider) { (void)provider; abort(); }
void vk_mem_buffer_write_completed(void *provider, VkBuffer buffer, uint64_t address, uint64_t size, int mirrored) {
    (void)provider; (void)buffer; (void)address; (void)size; (void)mirrored; abort();
}
VKAPI_ATTR VkResult VKAPI_CALL vkResetDescriptorPool(VkDevice device, VkDescriptorPool pool,
                                                   VkDescriptorPoolResetFlags flags) {
    (void)device; (void)pool; (void)flags; abort();
}
VKAPI_ATTR void VKAPI_CALL vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool pool,
                                                  const VkAllocationCallbacks *allocator) {
    (void)device; (void)pool; (void)allocator; abort();
}
void vk_texture_publication_release(TextureImagePublication *publication) { assert(!publication); }

typedef struct {
    uint64_t fence;
    void (*done)(void *);
    void (*cancel)(void *, int);
    void *owner;
} Completion;
static Completion final[2];
void vk_completion_add_owned(uint64_t fence, void (*complete)(void *), void (*cancel)(void *, int), void *owner) {
    assert(!held_lock && fence >= 1 && fence <= 2 && !final[fence - 1].owner);
    final[fence - 1] = (Completion){fence, complete, cancel, owner};
}


#include "mfb_payload_types_under_test.h"

struct VkExecGraphicsDraw {
    MfbDraw *fallback;
    VkPipeState state;
    VkGraphicsPipelineUse use;
    VkExecGraphicsScratch *scratch;
    const void *payload;
    uint32_t opcode;
};

static uint64_t waited_bytes;

static int mfb_transform_stopped(void) { return vk_sync_stopping() || vk_device_is_lost(); }

static VkExecGraphicsResult graphics_scratch_ready(VkExec *ex, VkExecGraphicsDraw *draw, int ordered) {
    (void)ex; (void)draw; (void)ordered;
    abort();  // Neither tested late cohort can require a second allocation.
}

void resource_core_budget_readiness(int required, RcBudgetReadiness *out) {
    assert(required);
    *out = (RcBudgetReadiness){.records_available=1,.usable_mask=1u<<RC_BUDGET_RAM};
}

VkSyncProgressResult vk_sync_progress_wait_prior(uint64_t fence) {
    (void)fence;
    abort();  // The current scene cannot be its own supplier.
}

VkSyncProgressResult vk_sync_progress_wait_capacity(const RcVmaDependency *dependency, int (*spare_ready)(void *),
                                                     void *context) {
    VkDrawScratchWaitContext *wait = context;
    assert(spare_ready && dependency->selected && dependency->peak.amount[RC_BUDGET_RAM] == CHUNK_BYTES);
    waited_bytes = wait->bytes;
    return VK_SYNC_PROGRESS_STOPPED;
}

#include "graphics_payload_under_test.h"

static void check_shape(void) {
    static const GfxShaderRes zero = {.slot = 0}, array = {.slot = -1}, nonzero = {.slot = 1};
    const VkPipeBinding bindings[] = {
        {.stage = GFX_STAGE_TS, .kind = VK_PIPE_SUPPORT, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
        {.binding = 1, .stage = GFX_STAGE_TS, .kind = GFX_RES_UBO, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .res = &zero},
        {.binding = 2, .stage = GFX_STAGE_MS, .kind = GFX_RES_UBO, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .count = 3, .res = &array},
        {.stage = GFX_STAGE_FS, .kind = VK_PIPE_SUPPORT, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .set = 1},
        {.binding = 1, .stage = GFX_STAGE_FS, .kind = GFX_RES_UBO, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .count = 3, .res = &nonzero, .set = 1},
        {.binding = 2, .stage = GFX_STAGE_FS, .kind = GFX_RES_UBO, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .res = &zero, .set = 1},
    };
    VkPipeInfo info = {.bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS, .n_sets = 2,
        .n_bindings = sizeof bindings / sizeof bindings[0], .bindings = bindings};
    VkBindRecipe *recipe = vk_bind_recipe_create(&info, 0);
    assert(recipe && recipe->info == &info);
    uint32_t slots = 0;
    for (uint32_t i = 0; i < recipe->n_ops; i++) {
        const VkBindRecipeOp *op = &recipe->op[i];
        if (op->kind == VK_BR_SUPPORT) slots |= 1u << GRAPHICS_PAYLOAD_SUPPORT;
        if (op->kind != VK_BR_UBO) continue;
        for (uint32_t k = 0; k < op->count; k++)
            if (recipe->input[op->first + k].slot == 0) slots |= 1u << op->stage;
    }
    free(recipe);

    GraphicsPayloadDemand demand;
    unsigned support = GRAPHICS_PAYLOAD_SUPPORT;
    assert(graphics_payload_demand(&info, 16, 1, &demand));
    assert(slots == ((1u << NVN_STAGE_FS) | (1u << NVN_STAGE_TASK) | (1u << NVN_STAGE_MESH) | (1u << support)));
    assert(demand.slots == slots && demand.bytes == 7680 && demand.alignment == 256);
    assert(demand.offsets[NVN_STAGE_FS] == 0 && demand.offsets[NVN_STAGE_TASK] == 2048 &&
           demand.offsets[NVN_STAGE_MESH] == 4096 && demand.offsets[support] == 6144);
    assert(graphics_payload_demand(&info, 4096, 0, &demand));
    assert(demand.bytes == 4096 && demand.slots == (1u << support));
    Chunk tail = {.size = 8191, .used = 7};
    VkDeviceSize offset = 13;
    assert(!graphics_payload_fit(&demand, &tail, &offset) && offset == 13 && tail.used == 7);
    tail.size++;
    assert(graphics_payload_fit(&demand, &tail, &offset) && offset == 4096 && tail.used == 7);
    assert(!graphics_payload_demand(&info, 384, 1, &demand));
    assert(!graphics_payload_demand(&info, UINT64_C(1) << 63, 1, &demand));
    assert(demand.bytes == 4096 && demand.slots == (1u << support));
}


static void check_mfb_payload(VkExec *ex, const VkPipeState *state, const VkPipeInfo *graphics) {
    const GfxShaderRes zero = {.slot = 0};
    const VkPipeBinding phase_binding = {.stage = GFX_STAGE_CS, .kind = GFX_RES_UBO,
        .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .res = &zero};
    const VkPipeInfo phase = {.bind_point = VK_PIPELINE_BIND_POINT_COMPUTE, .n_sets = 1,
        .n_bindings = 1, .bindings = &phase_binding};
    const p_draw_mesh draw_payload = {.count = 1};
    MfbPhaseUse use = {.shader = (const GfxShader *)(uintptr_t)2, .info = &phase};
    MfbDraw mfb = {.task = use, .mesh = use};
    VkExecGraphicsDraw draw = {.state = *state, .use.info = graphics, .opcode = OP_DRAW_MESH,
        .payload = &draw_payload, .fallback = &mfb};
    CbRes *owner = ex->dc->res;
    UpdateSlab *slab = owner->graphics_slabs;
    VkDeviceSize prior = slab->chunk.used;
    ex->resource_op = ++ex->resource_next;
    ex->ssbo[NVN_STAGE_TASK][0] = (p_bind_buf){.addr = 0x11110000, .size = 48};
    ex->ssbo[NVN_STAGE_MESH][0] = (p_bind_buf){.addr = 0x22220000, .size = 96};

    slab->chunk.used = CHUNK_BYTES;
    refuse = 1;
    unsigned tries = attempts;
    assert(mfb_scratch_cohort_ready(ex, &draw) == VK_EXEC_GRAPHICS_STOPPED);
    assert(attempts == tries + 1 && waited_bytes == 16384);
    assert(!mfb.scratch_owner && !mfb.task.scratch && !mfb.mesh.scratch && !draw.scratch &&
           !mfb.scratch_prepared && slab->chunk.used == CHUNK_BYTES);
    refuse = 0;
    slab->chunk.used = prior;

    assert(mfb_scratch_cohort_ready(ex, &draw) == VK_EXEC_GRAPHICS_READY);
    assert(mfb.scratch_owner->start == prior && mfb.scratch_owner->demand.bytes == 16384);
    assert(slab->chunk.used == prior + 16384 && mfb.task.scratch->stage_override == NVN_STAGE_TASK &&
           mfb.mesh.scratch->stage_override == NVN_STAGE_MESH && draw.scratch->stage_override == 0);
    assert(mfb.task.scratch->start == prior && mfb.mesh.scratch->start == prior + 4096 &&
           draw.scratch->start == prior + 8192);
    assert(mfb.task.scratch->ordinal == ex->resource_op && mfb.mesh.scratch->ordinal == ex->resource_op &&
           draw.scratch->ordinal == ex->resource_op);
    VkDescriptorBufferInfo c0;
    uint64_t addr;
    const uint8_t *bank = graphics_payload_view(mfb.task.scratch, NVN_STAGE_TASK, &c0);
    memcpy(&addr, bank + 0x670, sizeof addr);
    assert(addr == 0x11110000 && c0.offset == prior);
    assert(!graphics_payload_view(mfb.task.scratch, NVN_STAGE_MESH, &c0));
    bank = graphics_payload_view(mfb.mesh.scratch, NVN_STAGE_MESH, &c0);
    memcpy(&addr, bank + 0x770, sizeof addr);
    assert(addr == 0x22220000 && c0.offset == prior + 4096);
    vk_exec_draw_graphics_scratch_finish(&draw.scratch);
    vk_exec_draw_graphics_scratch_finish(&mfb.mesh.scratch);
    vk_exec_draw_graphics_scratch_finish(&mfb.task.scratch);
    vk_exec_draw_graphics_scratch_finish(&mfb.scratch_owner);
    assert(slab->chunk.used == prior);

    mfb = (MfbDraw){.task = use, .mesh = use, .final_mode = MFB_FINAL_PASS_COMPAT};
    assert(mfb_scratch_cohort_ready(ex, &draw) == VK_EXEC_GRAPHICS_READY);
    assert(mfb.late_capacity == 12288 && mfb.late_offset == 8192 && !draw.scratch &&
           mfb.scratch_owner->demand.bytes == 20480);
    assert(mfb_late_scratch_ready(ex, &draw) == VK_EXEC_GRAPHICS_READY);
    assert(draw.scratch->start == prior + mfb.late_offset && draw.scratch->demand.bytes == 8192 &&
           draw.scratch->ordinal == ex->resource_op && draw.scratch->cohort == mfb.scratch_owner);
    mfb.mesh.scratch->exposed = 1;
    vk_exec_draw_graphics_scratch_finish(&draw.scratch);
    vk_exec_draw_graphics_scratch_finish(&mfb.mesh.scratch);
    vk_exec_draw_graphics_scratch_finish(&mfb.task.scratch);
    vk_exec_draw_graphics_scratch_finish(&mfb.scratch_owner);
    vk_exec_draw_update_prefix_completed(ex, ex->fence);
    assert(slab->chunk.used == prior + 20480 && attempts == tries + 1 && owner->graphics_slabs == slab);
}

static void check_custody(void) {
    context.vma = (VmaAllocator)(uintptr_t)1;
    context.device = (VkDevice)(uintptr_t)1;
    context.props.limits.minUniformBufferOffsetAlignment = 4096;
    context.mem_props.memoryTypeCount = context.mem_props.memoryHeapCount = 1;
    context.mem_props.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    context.mem_props.memoryHeaps[0].size = UINT64_C(1) << 30;
    DrawCtx recorder = {0}, later_recorder = {0};
    VkExec ex = {.dc = &recorder, .fence = 1}, later = {.dc = &later_recorder, .fence = 2};
    dc = &recorder;
    const GfxShaderRes c0_resource = {.slot = 0};
    const VkPipeBinding bindings[] = {
        {.stage = GFX_STAGE_VS, .kind = VK_PIPE_SUPPORT, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
        {.binding = 1, .stage = GFX_STAGE_VS, .kind = GFX_RES_UBO, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .res = &c0_resource},
    };
    const VkPipeInfo info = {.bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS, .n_bindings = 2, .bindings = bindings};
    const VkPipeState state = {.vs = (const GfxShader *)(uintptr_t)1};
    const p_draw draw = {.count = 3, .base_instance = 19};
    ex.ssbo[NVN_STAGE_VS][0] = (p_bind_buf){.addr = 0x12345678, .size = 80};
    VkExecGraphicsScratch *grant = NULL;
    RcVmaDependency dependency;
    uint64_t bytes;

    assert(vk_exec_draw_graphics_scratch_prepare(&ex, &state, &info, OP_DRAW, &draw, 0, &grant, &bytes, &dependency)
           == VK_NOT_READY);
    assert(bytes == 8192 && !grant && !dependency.selected && !attempts && !ex.resource_next && !recorder.res);
    refuse = 1;
    assert(vk_exec_draw_graphics_scratch_prepare(&ex, &state, &info, OP_DRAW, &draw, 1, &grant, &bytes, &dependency)
           == VK_NOT_READY);
    assert(bytes == 8192 && !grant && dependency.selected && dependency.peak.amount[RC_BUDGET_RAM] == CHUNK_BYTES &&
           attempts == 1 && !ex.resource_next && !recorder.res);
    const RcVmaDependency refused = dependency;
    refuse = 0;

    stop_during_create = 1;
    assert(vk_exec_draw_graphics_scratch_prepare(&ex, &state, &info, OP_DRAW, &draw, 1, &grant, &bytes, &dependency)
           == VK_ERROR_INITIALIZATION_FAILED);
    assert(stopping && !grant && !ex.resource_next && !recorder.res && attempts == 2 && nspare_chunk == 1);
    stop_during_create = stopping = 0;
    assert(vk_exec_draw_graphics_scratch_prepare(&ex, &state, &info, OP_DRAW, &draw, 0, &grant, &bytes, &dependency)
           == VK_SUCCESS);
    assert(grant && grant->owner == recorder.res && final[0].owner == recorder.res && !ex.resource_next && attempts == 2);
    VkDescriptorBufferInfo c0;
    const uint8_t *bank = graphics_payload_view(grant, NVN_STAGE_VS, &c0);
    uint64_t addr;
    uint32_t first;
    assert(bank && c0.range == VK_C0_BYTES && c0.offset == 0);
    memcpy(&addr, bank + 0x110, sizeof addr);
    memcpy(&first, bank + 0x644, sizeof first);
    assert(addr == 0x12345678 && first == 19);

    ex.resource_op = ++ex.resource_next;
    ex.in_pass = ex.has_vp = 1;
    ex.vp[0][2] = 100;
    ex.vp[0][3] = 120;
    ex.pass_scale = 2;
    ex.point_size = 9;
    graphics_payload_bound = grant;
    VkDescriptorBufferInfo support = support_descriptor(&ex);
    const uint8_t *mapped_support = grant->slab->chunk.map + support.offset;
    float width, point, hdr;
    memcpy(&width, mapped_support + 160, sizeof width);
    memcpy(&point, mapped_support + 1392, sizeof point);
    memcpy(&hdr, mapped_support + 1440, sizeof hdr);
    assert(support.buffer == c0.buffer && support.offset == 4096 && support.range == SUPPORT_BYTES);
    assert(width == 200 && point == 9 && hdr == 120);
    graphics_payload_bound = NULL;
    vk_exec_draw_graphics_scratch_finish(&grant);
    assert(!grant && recorder.res->graphics_slabs->chunk.used == 8192);

    assert(vk_exec_draw_graphics_scratch_prepare(&ex, &state, &info, OP_DRAW, &draw, 0, &grant, &bytes, &dependency)
           == VK_SUCCESS);
    assert(grant->start == 8192 && grant->slab->chunk.used == 16384 && attempts == 2);
    vk_exec_draw_graphics_scratch_finish(&grant);
    assert(!grant && recorder.res->graphics_slabs->chunk.used == 8192);

    UpdateSlab *inline_slab = NULL;
    assert(update_slab_create(256, 1, &inline_slab, &dependency) == VK_SUCCESS);
    VkBuffer inline_buffer = inline_slab->chunk.buf;
    update_publish(recorder.res, inline_slab);
    vk_exec_draw_update_prefix_completed(&ex, ex.fence);
    assert(!recorder.res->update_slabs && recorder.res->graphics_slabs->chunk.used == 8192);
    assert(nspare_chunk == 1 && spare_chunk[0].buf == inline_buffer && inline_buffer != c0.buffer);
    memcpy(&width, mapped_support + 160, sizeof width);
    assert(width == 200);

    const RcBudgetReadiness readiness = {.records_available = 1, .usable_mask = 1u << RC_BUDGET_RAM};
    assert(!vk_exec_draw_graphics_scratch_prior_useful(&later, bytes, &refused, &readiness));
    handed = ex.fence;
    assert(vk_exec_draw_graphics_scratch_prior_useful(&later, bytes, &refused, &readiness) == ex.fence);
    assert(!vk_exec_draw_graphics_scratch_prior_useful(&ex, bytes, &refused, &readiness));

    assert(vk_exec_draw_graphics_scratch_prepare(&later, &state, &info, OP_DRAW, &draw, 0, &grant, &bytes, &dependency)
           == VK_SUCCESS);
    assert(grant->slab->chunk.buf == inline_buffer && !nspare_chunk && attempts == 3);
    vk_exec_draw_graphics_scratch_finish(&grant);
    assert(!grant && !later_recorder.res->graphics_slabs && nspare_chunk == 1);

    assert(vk_exec_draw_graphics_scratch_prepare(&later, &state, &info, OP_DRAW, &draw, 0, &grant, &bytes, &dependency)
           == VK_SUCCESS);
    graphics_payload_bound = grant;
    assert(support_descriptor(&later).buffer == inline_buffer);
    graphics_payload_bound = NULL;
    vk_exec_draw_graphics_scratch_finish(&grant);
    assert(!grant && later_recorder.res->graphics_slabs && !nspare_chunk);

    dc = &recorder;
    check_mfb_payload(&ex, &state, &info);

    done = ex.fence;
    final[0].done(final[0].owner);
    assert(nspare_chunk == 1 && spare_chunk[0].buf == c0.buffer);
    final[1].cancel(final[1].owner, 0);
    assert(!graphics_head && !graphics_tail && nspare_chunk == 2);
    assert(spare_chunk[1].buf == inline_buffer);
    RcAdmissionVector deficit = {0};
    deficit.amount[RC_BUDGET_RAM] = UINT64_MAX;
    assert(reclaimer(reclaim_context, &deficit) == RC_BUDGET_RECLAIM_DESTROYED);
    assert(creates == destroys && !nspare_chunk);
    vk_exec_draw_scratch_shutdown();
}

int main(void) {
    check_shape();
    check_custody();
    puts("graphics draw payload: exact packing, refusal/stop, late support, final-only custody passed");
}
