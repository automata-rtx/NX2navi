"""Check the production ordered UBO planner, scratch initialization and descriptor.

The fixture models a retained native allocation and Vulkan activity in host
memory, and checks the real source, scratch ownership, and effect proof paths.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]


def function(source, name):
    match = re.search(r"^(?:static )?[A-Za-z_][\w \t*]*\b" + re.escape(name) + r"\([^;{}]*\)\s*\{", source, re.M)
    if match is None:
        raise ValueError(f"Missing production function {name}")
    start = match.end()
    depth = 1
    stop = start
    while depth:
        depth += (source[stop] == "{") - (source[stop] == "}")
        stop += 1
    return source[match.start():stop] + "\n"


PREFIX = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#define rc_registry_runtime registry_unused_runtime
#include "resource_core_registry.c"
#undef rc_registry_runtime
#include "resource_core_budget.h"

#define OK(result) assert((result) == RC_REGISTRY_OK)
#define PERMISSION_LOCAL_RANGES 4
enum { BACKING = 3, ALIGN = 256, OUT_OFFSET = 256, MAX_BYTES = 64 * 1024, MAX_UPDATE = 64 };
typedef struct {
    uint64_t address, offset, size, update_offset, update_size;
    uint64_t scene, update_op, read_op;
} FixtureRange;
static FixtureRange input;
enum { VK_MCLS_DEVICE, VK_MCLS_SCRATCH, VK_MUSE_GPU_WRITE, VK_MUSE_UBO, VK_MUSE_CPU_READ };
enum { GFX_RES_UBO, VK_PIPE_SUPPORT, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER };
enum { GFX_STAGE_VS, GFX_STAGE_FS, GFX_STAGE_TS, GFX_STAGE_MS, GFX_STAGE_CS };
enum { NVN_STAGE_VS, NVN_STAGE_FS, NVN_STAGE_TASK, NVN_STAGE_MESH, NVN_STAGE_CS };
enum { VK_C0_BYTES = 2048, SUPPORT_BYTES = 16, MAX_BINDINGS = 64 };
enum { OP_DRAW, OP_DRAW_IDX, OP_DRAW_IDX_IND, OP_DRAW_MESH, OP_DRAW_MESH_IND, NVN_INDEX_TYPE_UNSIGNED_BYTE };
typedef enum { VK_PIPELINE_BIND_POINT_GRAPHICS, VK_PIPELINE_BIND_POINT_COMPUTE } VkPipelineBindPoint;
typedef enum {
    VK_EXEC_HOST_INPUT_READY, VK_EXEC_HOST_INPUT_STOPPED, VK_EXEC_HOST_INPUT_UNSUPPORTED, VK_EXEC_HOST_INPUT_CAPACITY
} VkExecHostInputResult;
typedef enum {
    VK_SUCCESS, VK_NOT_READY, VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
    VK_ERROR_INITIALIZATION_FAILED, VK_ERROR_DEVICE_LOST, VK_ERROR_TOO_MANY_OBJECTS, VK_ERROR_FEATURE_NOT_PRESENT
} VkResult;
typedef struct { int selected; RcAdmissionVector peak; RcBudgetReadiness before; } RcVmaDependency;
typedef void *VmaAllocation;
typedef struct { int slot; } GfxShaderRes;
typedef struct { unsigned stage, count; int kind, type; const GfxShaderRes *res; } VkPipeBinding;
typedef struct {
    uint32_t n_bindings, n_sets;
    VkPipelineBindPoint bind_point;
    const VkPipeBinding *bindings;
} VkPipeInfo;
typedef void GfxShader, prog_t;
typedef struct { const GfxShader *vs, *fs, *ts; int prim_restart; } VkPipeState;
typedef struct { int base_instance; } p_draw;
typedef struct { int base_instance, count, itype; } p_draw_idx;
typedef struct {
    uint64_t minUniformBufferOffsetAlignment, maxUniformBufferRange, maxStorageBufferRange, minStorageBufferOffsetAlignment;
} VkPhysicalDeviceLimits;
typedef struct { VkPhysicalDeviceLimits limits; } VkPhysicalDeviceProperties;
typedef struct { int phys; VkPhysicalDeviceProperties props; } VkCtx;
typedef uint64_t VkBuffer, VkDeviceSize;
enum { SNAPSHOT = 1, NATIVE, OTHER_MIRROR, STAGING, MERGED };
typedef struct { VkBuffer buffer; uint64_t offset, range; } VkDescriptorBufferInfo;
typedef struct { uint64_t capture, addr, size, align; uint32_t region, reserved; } VkUsnapLease;
typedef enum {
    VK_USNAP_RESOLVE_READY, VK_USNAP_RESOLVE_NATIVE_ONLY, VK_USNAP_RESOLVE_ORDERED_PRODUCER,
    VK_USNAP_RESOLVE_SOURCE_ADVANCED, VK_USNAP_RESOLVE_MAPPING_STALE, VK_USNAP_RESOLVE_NO_CAPACITY,
    VK_USNAP_RESOLVE_ALIGNMENT, VK_USNAP_RESOLVE_UNAVAILABLE
} VkUsnapResolveResult;
typedef enum { VK_EXEC_UNIFORM_UPDATE_NONE, VK_EXEC_UNIFORM_UPDATE_READY, VK_EXEC_UNIFORM_UPDATE_STALE }
    VkExecUniformUpdateRead;

typedef struct { RcInterval interval; } MemBackingCapture;
typedef struct { VkBuffer buf; uint8_t *cpu, *map; int cpu_current; } Arena;
typedef struct {
    uint64_t lo, hi, off;
    MemBackingCapture *mapping;
    void *import;
    VkUsnapResolveResult unavailable;
} Reg;
static struct {
    uint64_t capture, hits, gen;
    int expected, overlapping, on, nreg;
    Reg *reg;
    Arena *arena;
    struct { RcRegistryGpuCapture read; } producer;
    RcSourceRange *permission_ranges;
    uint32_t permission_capacity;
} U;
static int permission_lock, spare_lock;
static void plat_mutex_lock(int *lock) { assert((lock == &permission_lock || lock == &spare_lock) && !(*lock)++); }
static void plat_mutex_unlock(int *lock) { assert((lock == &permission_lock || lock == &spare_lock) && (*lock)-- == 1); }

typedef struct { VkBuffer buffer; uint64_t offset, avail; void *alloc; int cls; } VkMemSpan;
typedef struct { uint64_t addr, size; } p_bind_buf;
typedef struct DrawCtx DrawCtx;
typedef struct VkExecGraphicsScratch VkExecGraphicsScratch;
typedef struct VkExecBufferScratchReceipt VkExecBufferScratchReceipt;
typedef struct {
    uint64_t cb, fence, resource_op, resource_next;
    int in_pass, recorded;
    void *prog;
    DrawCtx *dc;
    p_bind_buf ubo[8][18], ssbo[8][16];
} VkExec;
typedef struct { uint64_t dst, size; uint8_t data[MAX_UPDATE]; } p_update_ub;
typedef struct { VkMemSpan span; uint64_t mapping, address; } VkMemSpanCapture;
typedef struct { uint64_t address, size; RcRegistryPosition output; } VkMemBufferInlineProof;
typedef struct { VkMemSpan span; VkMemSpanCapture *hold; RcInterval *writes; uint32_t count; } VkExecUpdateDestination;
typedef struct { uint64_t srcOffset, dstOffset, size; } VkBufferCopy;
typedef struct { uint64_t fence; void (*fn)(void *); void (*cancel)(void *, int); void *arg; } Pending;

static RcRegistry *registry;
static Arena arena = {.buf = SNAPSHOT};
static Reg region;
static MemBackingCapture mapping;
static VkExec recorder;
static uint64_t live_mapping;
static VkBuffer selected, written_buffer;
static RcRegistryWrite update_ticket;
static RcRegistryBufferSpan update_native;
static unsigned native_holds, copies, barriers, notes, commits, gpu_writes;
static unsigned published, retired, completed, canceled, uncertain;
static unsigned budget_refusals, scratch_creates, scratch_releases, refused, merge_copies;
static int recording_failed, capacity_refused, remap_during_copy;
static uint8_t guest[MAX_BYTES];
static uint8_t buffers[MERGED + 1][OUT_OFFSET + MAX_BYTES + ALIGN];

static uint8_t original_byte(uint64_t offset) { return (uint8_t)(0x21 + offset % 93); }
static struct { unsigned ub_updates, ub_pass_breaks; } vk_exec_frame;

static RcRegistry *rc_registry_runtime(void) { return registry; }
static RcRegistryPosition vk_exec_resource_position(void) {
    return (RcRegistryPosition){recorder.fence, recorder.resource_op * 2};
}
static _Noreturn void rt_fatal(const char *message) { fputs(message, stderr); abort(); }
static RcRegistryResult vk_mem_canonical_source_qualify_expected(const MemBackingCapture *m, const void *import) {
    assert(m == &mapping && import == &region);
    if (remap_during_copy && buffers[MERGED][OUT_OFFSET] != 0xe9) {
        remap_during_copy = 0;
        live_mapping++;
    }
    return m->interval.mapping == live_mapping ? RC_REGISTRY_OK : RC_REGISTRY_STALE;
}
static int mem_backing_current_range(const MemBackingCapture *m, uint64_t address, uint64_t size) {
    assert(m == &mapping && address >= input.address && address - input.address + size <= m->interval.range.size);
    return m->interval.mapping == live_mapping;
}
static const RcInterval *mem_backing_intervals(const MemBackingCapture *m, uint32_t *count) {
    assert(m == &mapping);
    *count = 1;
    return &m->interval;
}
static int nvn_gpu_only(uint64_t addr) { (void)addr; return 0; }
static int vk_mem_lookup(uint64_t addr, uint64_t size, VkMemSpan *span) {
    (void)addr; (void)size; (void)span;
    abort(); // Every tested address is covered by its captured region.
}

static int vk_mem_span_capture_current(const VkMemSpanCapture *, const VkMemSpan *);
static int vk_mem_span_record_input(VkMemSpanCapture *hold, const VkMemSpan *span) {
    return vk_mem_span_capture_current(hold, span);
}
#define VK_MEM_BOUND(span) do { assert((span).buffer); } while (0)

static uint32_t vk_exec_upd_top(uint32_t n) { return n; }
static RcRegistryResult vk_mem_span_native_input(uint64_t addr, uint64_t size, int clamp,
                                                 VkMemSpan *span, VkMemSpanCapture **hold) {
    assert(!clamp && !*hold && addr >= input.address && addr - input.address + size <= mapping.interval.range.size);
    *span = (VkMemSpan){selected, input.offset + addr - input.address, size, NULL, VK_MCLS_DEVICE};
    *hold = malloc(sizeof **hold);
    assert(*hold);
    **hold = (VkMemSpanCapture){*span, live_mapping, addr};
    native_holds++;
    return RC_REGISTRY_OK;
}
static int vk_mem_span_capture_current(const VkMemSpanCapture *hold, const VkMemSpan *span) {
    return hold && hold->mapping == live_mapping && selected == span->buffer &&
        hold->span.buffer == span->buffer && hold->span.offset == span->offset && hold->span.avail == span->avail;
}
static void vk_mem_span_capture_release(VkMemSpanCapture **hold) {
    if (!*hold) return;
    assert(native_holds);
    native_holds--;
    free(*hold);
    *hold = NULL;
}
static uint32_t vk_mem_span_input_intervals(const VkMemSpanCapture *hold, uint64_t addr, uint64_t size,
                                            RcInterval **out) {
    assert(!*out && addr == hold->address && size == hold->span.avail);
    *out = malloc(sizeof **out);
    assert(*out);
    **out = (RcInterval){addr, hold->mapping, {BACKING, input.offset + addr - input.address, size}};
    return 1;
}
static int vk_mem_span_input_cpu_visible(const VkMemSpanCapture *hold) { assert(hold); return 0; }
static int vk_mem_cpu_visible_span(const VkMemSpan *span, uint64_t addr, uint64_t size) {
    assert(span && addr && size);
    return 0;
}
static RcRegistryResult vk_usnap_buffer_fragments(const VkMemSpanCapture *hold, const VkMemSpan *span,
    uint64_t address, uint64_t size, RcRegistryPosition read, const VkMemBufferInlineProof *proofs,
    uint32_t proof_count, RcRegistryBufferFragment *out, uint32_t capacity, uint32_t *count) {
    assert(address && size && out && capacity && count && !rc_registry_position_compare(read, vk_exec_resource_position()));
    *count = 0;
    if (!vk_mem_span_capture_current(hold, span)) return RC_REGISTRY_STALE;
    for (uint32_t i = 0; i < proof_count; ++i) {
        assert(proofs[i].address >= address && proofs[i].size &&
               proofs[i].address - address + proofs[i].size <= size &&
               rc_registry_position_compare(proofs[i].output, read) < 0);
    }
    return RC_REGISTRY_OK;
}
static int vk_mem_span_buffer_location(const VkMemSpanCapture *hold, const VkMemSpan *span,
                                       RcRegistryBufferLocation *location) {
    if (!vk_mem_span_capture_current(hold, span)) return 0;
    *location = (RcRegistryBufferLocation){span->buffer, live_mapping, span->offset};
    return 1;
}
static void resource_effects_buffer_prepare_native(const RcInterval *ranges, uint32_t count, uint64_t address,
                                                    RcRegistryBufferLocation location) {
    assert(update_ticket.id && !update_native.native.allocation && count == 1 && ranges->address == address &&
           location.allocation == selected && location.offset == ranges->range.offset);
    update_native = (RcRegistryBufferSpan){*ranges, location};
}
static void vk_exec_record_native_input_provider(VkExec *ex, VkMemSpanCapture **hold) {
    assert(ex == &recorder && *hold);
    // The test-local native recorder releases this transient capture. Its later
    // descriptor hold is separately exercised at the completion boundary.
    vk_mem_span_capture_release(hold);
}
static void vk_exec_barrier(VkExec *ex) { assert(ex == &recorder); barriers++; ex->in_pass = 0; }
#define VK_MEM_PICK(span) do { (void)(span); abort(); } while (0)
static void note_written(VkExec *ex, uint64_t addr, uint64_t size, const VkMemSpan *span) {
    (void)ex; (void)addr; (void)size; (void)span;
    abort(); // No fallback destination.
}
static void note_buffer_written(VkExec *ex, uint64_t addr, uint64_t size, const VkMemSpan *span,
                                int visible, const RcInterval *ranges, uint32_t count) {
    assert(ex == &recorder && !visible && count == 1 && ranges->address == addr &&
           ranges->range.offset == input.offset + addr - input.address && ranges->range.size == size &&
           span->buffer == selected && span->offset == input.offset + addr - input.address && barriers == 1 && !copies);
    notes++;
}
static void vkCmdCopyBuffer(uint64_t cb, VkBuffer src, VkBuffer dst, uint32_t count, const VkBufferCopy *copy) {
    assert(cb == recorder.cb && src == STAGING && dst == selected && count == 1 && notes == 1 && !commits);
    assert(copy->srcOffset == ALIGN && copy->size == input.update_size);
    assert(copy->dstOffset == input.offset + input.update_offset);
    memcpy(buffers[dst] + OUT_OFFSET + (copy->dstOffset - input.offset), buffers[src] + copy->srcOffset, copy->size);
    written_buffer = dst;
    copies++;
}
static void commit_recorded_writes(VkExec *ex) {
    assert(ex == &recorder && copies == 1 && update_native.native.allocation == written_buffer);
    OK(rc_registry_buffer_write_record(registry, update_ticket, update_native,
        (RcRegistryPosition){ex->fence, ex->resource_op * 2 + 1}));
    update_ticket = (RcRegistryWrite){0};
    update_native = (RcRegistryBufferSpan){0};
    commits++;
}
static void vk_mem_gpu_wrote(const VkMemSpan *span, uint64_t size) {
    assert(span->buffer == written_buffer && span->avail == size && commits == 1);
    gpu_writes++;
}
static void vk_mem_count(int cls, int use, uint64_t size) {
    if (use == VK_MUSE_CPU_READ) {
        assert(cls == VK_MCLS_SCRATCH && size == input.size);
        merge_copies++;
    } else assert(cls == VK_MCLS_DEVICE && use == VK_MUSE_GPU_WRITE && size && gpu_writes == 1);
}
'''


GRAPHICS_STUBS = r'''
struct CbRes {
    UpdateSlab *graphics_slabs;
    CbRes *graphics_prev, *graphics_next;
    uint64_t fence;
};
struct DrawCtx {
    CbRes *res;
    uint64_t res_fence;
    int pb_spoiled;
    VkUsnapLease *prep_capture;
};
static CbRes scratch_owner, *graphics_head, *graphics_tail;
static DrawCtx draw_context, *dc = &draw_context;
static VkExecGraphicsScratch *graphics_payload_current, *graphics_payload_bound;
static struct { uint64_t ubo_max, ubo_align, sbo_max, sbo_align; } LIM;
static const VkCtx device = {.phys = 5, .props.limits = {
    .minUniformBufferOffsetAlignment = ALIGN, .maxUniformBufferRange = MAX_BYTES, .maxStorageBufferRange = 8 * MAX_BYTES,
}};
static unsigned device_queries, readiness_queries;
static RcAdmission budget;
static RcAdmissionRecord charges[8];

static const VkCtx *vk_ctx(void) { return &device; }
static void vkGetPhysicalDeviceProperties(int phys, VkPhysicalDeviceProperties *out) {
    assert(phys == device.phys);
    *out = (VkPhysicalDeviceProperties){.limits.minStorageBufferOffsetAlignment = ALIGN / 2};
    device_queries++;
}
void resource_core_budget_readiness(int required, RcBudgetReadiness *out) {
    assert(required);
    *out = (RcBudgetReadiness){.usable_mask = 3, .records_available = budget.free_head != RC_ADMISSION_NO_SLOT};
    for (unsigned domain = 0; domain < budget.domain_count; domain++)
        assert(rc_admission_available(&budget, domain, &out->available.amount[domain]) == RC_ADMISSION_OK);
    readiness_queries++;
}
RcAdmissionStatus resource_core_budget_reserve(RcBudgetProducer producer, int required,
                                                      const RcAdmissionVector *peak, RcBudgetTicket *out) {
    assert(producer == RC_BUDGET_BUFFER && required && !out->token.ledger);
    assert(peak->amount[RC_BUDGET_RAM] == peak->amount[RC_BUDGET_COMMIT]);
    RcAdmissionStatus result = rc_admission_reserve(&budget, producer, peak, &out->token);
    if (result == RC_ADMISSION_OK) out->producer = producer;
    else budget_refusals++;
    return result;
}
RcAdmissionStatus resource_core_budget_materialize(RcBudgetTicket *ticket, const RcAdmissionVector *actual) {
    return rc_admission_materialize(&budget, ticket->token, ticket->producer, actual, &ticket->token);
}
RcAdmissionStatus resource_core_budget_cancel(RcBudgetTicket *ticket) {
    RcAdmissionStatus result = rc_admission_cancel(&budget, ticket->token, ticket->producer);
    if (result == RC_ADMISSION_OK) *ticket = (RcBudgetTicket){0};
    return result;
}
RcAdmissionStatus resource_core_budget_retire(RcBudgetTicket *ticket) {
    return rc_admission_retire(&budget, ticket->token, ticket->producer, &ticket->token);
}
RcAdmissionStatus resource_core_budget_destroyed(RcBudgetTicket *ticket) {
    RcAdmissionStatus result = rc_admission_destroyed(&budget, ticket->token, ticket->producer);
    if (result == RC_ADMISSION_OK) *ticket = (RcBudgetTicket){0};
    return result;
}

static CbRes *cb_res(VkExec *ex) {
    assert(ex == &recorder && ex->dc == dc && !dc->res);
    scratch_owner.fence = ex->fence;
    dc->res = &scratch_owner;
    dc->res_fence = ex->fence;
    return dc->res;
}
static VkResult update_slab_create(uint64_t bytes, int allow_growth, UpdateSlab **out,
                                   RcVmaDependency *dependency) {
    assert(allow_growth && !*out && dependency && bytes <= sizeof buffers[MERGED]);
    if (capacity_refused) {
        dependency->selected = 1;
        return VK_NOT_READY;
    }
    assert(!scratch_owner.graphics_slabs);
    memset(buffers[MERGED], 0xe9, sizeof buffers[MERGED]);
    *out = calloc(1, sizeof **out);
    assert(*out);
    (*out)->chunk = (Chunk){.buf = MERGED, .map = buffers[MERGED], .size = sizeof buffers[MERGED]};
    scratch_creates++;
    return VK_SUCCESS;
}
static int scratch_placement_fits(uint64_t bytes, const RcVmaDependency *dependency) {
    assert(bytes && dependency->selected);
    return 1;
}
static void update_release(UpdateSlab *slab) {
    assert(slab && !slab->next && slab->chunk.buf == MERGED);
    scratch_releases++;
    free(slab);
}
static int vk_exec_recording_failed(void) { return recording_failed; }
static int vk_device_is_lost(void) { return 0; }
static int vk_sync_stopping(void) { return 0; }
static int nvn_stage_of(unsigned stage) { assert(stage == GFX_STAGE_VS); return NVN_STAGE_VS; }
static void count_use(DrawCtx *draw, int cls, int use, uint64_t size) {
    assert(draw == dc && (cls == VK_MCLS_SCRATCH || cls == VK_MCLS_DEVICE) && use == VK_MUSE_UBO && size);
}
static void vk_exec_required_graphics_unavailable(VkExec *ex, uint32_t op, const char *reason) {
    assert(ex == &recorder && !op && reason);
    recording_failed = 1;
    refused++;
}
static int plat_inc32(volatile int32_t *value) { return ++*value; }
static void rt_log(const char *format, ...) { assert(format); }

static void vk_c0_fill(uint8_t *map, int stage, const p_bind_buf *ssbo, const p_bind_buf *ubo,
                       const uint32_t *dimensions, uint32_t instance) {
    (void)map; (void)stage; (void)ssbo; (void)ubo; (void)dimensions; (void)instance;
    abort(); // The fixture has one cbuf3 binding and no C0 or support bindings.
}

typedef struct {
    VkExec *ex;
    int stage, direct_dispatch, c0_ready;
    const GfxShader *shader;
    VkExecBufferScratchReceipt *buffer_scratch;
    RcRegistryPosition read_position;
    VkDescriptorBufferInfo uniform[32];
    const uint8_t *uniform_bytes[32];
    uint32_t uniforms, leased;
    GraphicsUboMerge *merged[32];
    VkExecGraphicsScratch *merged_owner[32];
    VkUsnapLease lease[32];
    uint8_t c0[VK_C0_BYTES];
    uint32_t groups[3], base_instance;
} EffectInputCapture;

static int c0_on(void) { return 0; }
static VkExecBufferScratchReceipt *buffer_scratch_recording(const VkExec *ex) { (void)ex; abort(); }
static void buffer_scratch_expose(VkExec *ex, VkExecBufferScratchReceipt *receipt) {
    (void)ex; (void)receipt; abort();
}
static uint8_t *buffer_scratch_view(const VkExecBufferScratchReceipt *scratch, unsigned slot,
                                   VkDescriptorBufferInfo *view) {
    (void)scratch; (void)slot; (void)view;
    abort();
}
static int find_stage(DrawCtx *draw, const void *prog, int stage, const uint8_t **ctl, const uint8_t **code,
                      uint32_t *length) {
    (void)draw; (void)prog; (void)stage; (void)ctl; (void)code; (void)length;
    abort();
}
static int ctl_nvn2(const uint8_t *ctl) { (void)ctl; abort(); }
static void c0_capture_bytes(uint8_t *c0, const VkExec *ex, int stage, const uint32_t *groups, uint32_t instance,
                             int nvn2, const uint8_t *ctl) {
    (void)c0; (void)ex; (void)stage; (void)groups; (void)instance; (void)nvn2; (void)ctl;
    abort();
}
'''


CASES = r'''
typedef struct {
    VkDescriptorBufferInfo descriptor;
    VkMemSpanCapture *provider;
    CbRes *owner;
} Publication;

static void dispose(void *opaque) {
    Publication *publication = opaque;
    assert(publication->descriptor.buffer);
    if (publication->owner) {
        assert(publication->owner->graphics_slabs);
        update_release(graphics_detach(publication->owner));
    }
    vk_mem_span_capture_release(&publication->provider);
    *publication = (Publication){0};
    retired++;
}
static void complete(void *opaque) { completed++; dispose(opaque); }
static void cancel(void *opaque, int may_have_executed) {
    canceled++;
    uncertain += may_have_executed;
    dispose(opaque);
}
static void finish(Pending *pending, uint64_t done, uint64_t handed, int drained) {
    if (!pending->fence || !pending_disposable(*pending, done, handed, drained)) return;
    pending_dispose(*pending, done, handed);
    *pending = (Pending){0};
}

static const uint8_t *descriptor_bytes(VkDescriptorBufferInfo descriptor) {
    assert(descriptor.buffer && descriptor.buffer <= MERGED);
    uint64_t offset = descriptor.offset;
    if (descriptor.buffer == NATIVE || descriptor.buffer == OTHER_MIRROR) {
        assert(offset >= input.offset);
        offset = OUT_OFFSET + offset - input.offset;
    }
    assert(descriptor.range && offset + descriptor.range <= sizeof buffers[descriptor.buffer]);
    return buffers[descriptor.buffer] + offset;
}

static FixtureRange small_range(uint64_t bytes) {
    return (FixtureRange){.address = 0x1000, .offset = ALIGN, .size = bytes, .update_offset = bytes / 4,
                          .update_size = bytes / 4, .scene = 5, .update_op = 1, .read_op = 2};
}

static void begin(FixtureRange range) {
    assert(!registry && !native_holds && !scratch_owner.graphics_slabs && !graphics_head && !graphics_tail);
    const RcAdmissionDomain domains[] = {
        {RC_ADMISSION_RAM, 0, UINT64_MAX}, {RC_ADMISSION_COMMIT, 0, UINT64_MAX},
    };
    assert(rc_admission_init(&budget, 1, domains, 2, charges, sizeof charges / sizeof charges[0]) == RC_ADMISSION_OK);
    draw_context = (DrawCtx){0};
    scratch_owner = (CbRes){0};
    memset(&LIM, 0, sizeof LIM);
    recording_failed = 0;
    registry = rc_registry_create((RcRegistryConfig){16, 16, 2});
    assert(registry);
    input = range;
    live_mapping = 1;
    mapping = (MemBackingCapture){{input.address, live_mapping, {BACKING, input.offset, input.size}}};
    region = (Reg){input.address, input.address + input.size, OUT_OFFSET, &mapping, &region, 0};
    U.expected = U.on = U.nreg = 1;
    U.capture = 1;
    U.arena = &arena;
    arena.map = buffers[SNAPSHOT];
    U.reg = &region;
    recorder = (VkExec){.cb = 42, .fence = input.scene, .resource_op = input.update_op, .in_pass = 1, .dc = dc};
    recorder.ubo[NVN_STAGE_VS][0] = (p_bind_buf){input.address, input.size};
    OK(rc_registry_gpu_capture_begin(registry, &mapping.interval.range, 1, &U.producer.read));
    OK(rc_registry_declare_through(registry, vk_exec_resource_position()));
    memset(buffers, 0xe9, sizeof buffers);
    for (uint64_t i = 0; i < input.size; i++) guest[i] = original_byte(i);
    memcpy(buffers[SNAPSHOT] + OUT_OFFSET, guest, input.size);
    memcpy(buffers[NATIVE] + OUT_OFFSET, guest, input.size);
    memcpy(buffers[OTHER_MIRROR] + OUT_OFFSET, guest, input.size);
    selected = NATIVE;
    copies = barriers = notes = commits = gpu_writes = 0;
    written_buffer = 0;
}

static void end(void) {
    vk_exec_draw_update_history_end(recorder.fence);
    assert(!UPD.fence && !UPD.n && !native_holds && !scratch_owner.graphics_slabs);
    assert(!graphics_head && !graphics_tail && !graphics_payload_bound && !graphics_payload_current);
    assert(!budget.retained.amount[RC_BUDGET_RAM] && !budget.reserved.amount[RC_BUDGET_RAM] &&
           !budget.pending.amount[RC_BUDGET_RAM]);
    OK(rc_registry_gpu_capture_end(registry, &U.producer.read));
    rc_registry_destroy(registry);
    registry = NULL;
}

static RcRegistryWrite declare(uint64_t offset, uint64_t size, uint64_t ordinal) {
    RcRegistryWrite output;
    OK(rc_registry_write_begin_at(registry, (RcSourceRange){BACKING, input.offset + offset, size},
                                  RC_REGISTRY_BUFFER, (RcRegistryPosition){recorder.fence, ordinal}, &output));
    return output;
}
static void advance(uint64_t operation) {
    assert(operation > recorder.resource_op);
    recorder.resource_op = operation;
    OK(rc_registry_declare_through(registry, vk_exec_resource_position()));
}

static void emit_inline(RcRegistryWrite output_ticket, uint64_t offset, uint64_t size) {
    update_ticket = output_ticket;
    OK(rc_registry_declare_through(registry, (RcRegistryPosition){recorder.fence, recorder.resource_op * 2 + 1}));
    p_update_ub *op = calloc(1, sizeof *op);
    assert(op);
    assert(size <= sizeof op->data);
    op->dst = input.address + offset;
    op->size = size;
    for (uint64_t i = 0; i < size; i++) op->data[i] = (uint8_t)(0xa1 + i);
    memcpy(buffers[STAGING] + ALIGN, op->data, size);
    VkExecUpdateDestination output = {0};
    OK(vk_mem_span_native_input(op->dst, size, 0, &output.span, &output.hold));
    output.count = vk_mem_span_input_intervals(output.hold, op->dst, size, &output.writes);
    uint64_t old_generation = U.gen;
    update_begin(&recorder);
    update_emit(&recorder, op, output.span, &output, STAGING, ALIGN);
    assert(copies == 1 && commits == 1 && gpu_writes == 1 && !output.hold && !output.writes &&
           U.gen == old_generation + 1);
    assert(vk_exec_draw_update_history_defer(op, sizeof *op)); // Recorder frees the command only at scene end.
}

static RcRegistryResult inline_fragments(uint64_t total, VkExecUniformUpdateFragment *parts, uint32_t capacity,
                                          uint32_t *count) {
    VkMemSpan span;
    VkMemSpanCapture *hold = NULL;
    OK(vk_mem_span_native_input(input.address, total, 0, &span, &hold));
    RcRegistryResult result = vk_exec_uniform_update_fragments(&recorder, input.address, total, &span, hold,
        vk_exec_resource_position(), parts, capacity, count);
    vk_mem_span_capture_release(&hold);
    return result;
}

static const GfxShaderRes shader_ubo = {.slot = 3};
static const VkPipeBinding bindings[] = {
    {.stage = GFX_STAGE_VS, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .kind = GFX_RES_UBO, .res = &shader_ubo},
    {.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .kind = VK_PIPE_SUPPORT},
};
static const VkPipeInfo pipeline = {.bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS,
    .n_bindings = sizeof bindings / sizeof bindings[0], .bindings = bindings};

static VkResult prepare_draw(VkExecGraphicsScratch **grant, uint64_t *demand, RcVmaDependency *dep) {
    const VkPipeState state = {0};
    const p_draw op = {0};
    return vk_exec_draw_graphics_scratch_prepare(&recorder, &state, &pipeline, OP_DRAW, &op, 1, grant, demand, dep);
}

static VkExecGraphicsScratch plan_merge(void) {
    // Reserve preceding bytes to exercise a nonzero merge descriptor offset.
    VkExecGraphicsScratch plan = {.demand = {.alignment = ALIGN, .bytes = OUT_OFFSET},
                                  .info = &pipeline, .ordinal = recorder.resource_op};
    RcVmaDependency dependency = {0};
    assert(graphics_ubo_merge_plan(&recorder, &pipeline, &plan, &dependency) && !dependency.selected);
    return plan;
}

static VkExecGraphicsScratch plan_checked(void) {
    VkExecGraphicsScratch plan = plan_merge();
    GraphicsUboMerge *merge = graphics_ubo_merge_find(&plan, NVN_STAGE_VS, 3, input.address, input.size);
    assert(merge && plan.ubo_merge_count == 1 && merge->fragment_count == 1 && merge->gap_count == 2);
    assert(graphics_ubo_merge_current(&recorder, merge));
    const GraphicsUboFragment *fragment = &merge->fragments[0];
    assert(fragment->offset == input.update_offset && fragment->bytes == input.update_size);
    assert(fragment->output.scene == input.scene && fragment->output.ordinal == input.update_op * 2 + 1);
    assert(merge->offset == OUT_OFFSET && plan.demand.bytes >= OUT_OFFSET + input.size);
    assert(native_holds == 1 && budget.retained.amount[RC_BUDGET_RAM] == sizeof(GraphicsUboMerge) * GRAPHICS_UBO_MERGE_LIMIT);
    return plan;
}

static int bind_uniform(unsigned slot, int required, VkDescriptorBufferInfo *descriptor, const uint8_t **bytes) {
    return uniform_buffer_descriptor(&recorder, NVN_STAGE_VS, slot, input.address, input.size, ALIGN, required,
                                     VK_MUSE_UBO, descriptor, bytes);
}

static void expect_mixed(Publication out, uint64_t total, uint64_t offset, uint64_t length, uint8_t first) {
    assert(out.descriptor.offset % ALIGN == 0 && out.descriptor.range == total);
    const uint8_t *actual = descriptor_bytes(out.descriptor);
    for (uint64_t i = 0; i < total; i++) {
        uint8_t expected = original_byte(i);
        if (i >= offset && i - offset < length) expected = (uint8_t)(first + i - offset);
        assert(actual[i] == expected);
    }
}

static void inline_merge(FixtureRange range, int cancel_scene) {
    begin(range);
    uint64_t total = input.size, offset = input.update_offset, length = input.update_size;
    VkDescriptorBufferInfo old = {0};
    VkUsnapLease full = {0};
    const uint8_t *old_bytes = NULL;
    dc->prep_capture = &full;
    assert(bind_uniform(3, 1, &old, &old_bytes));
    assert(old.buffer == SNAPSHOT && old.range == total && old_bytes == descriptor_bytes(old));
    assert(old_bytes[offset] == original_byte(offset) && full.capture);
    dc->prep_capture = NULL;

    memset(guest, 0x19, total);
    RcRegistryWrite output = declare(offset, length, input.update_op * 2 + 1);
    emit_inline(output, offset, length);
    advance(input.read_op);
    RcRegistryPosition read = vk_exec_resource_position();
    assert(vk_usnap_resolve_at(input.address, total, ALIGN, read, NULL, NULL) == VK_USNAP_RESOLVE_ORDERED_PRODUCER);
    assert(!vk_usnap_lease_valid_at(&full, read) && old_bytes[offset] == original_byte(offset));
    uint8_t miss[MAX_BYTES] = {0};
    assert(upd_read_uniform(&recorder, input.address, total, miss) == VK_EXEC_UNIFORM_UPDATE_STALE && !miss[0]);
    expect_mixed((Publication){.descriptor = {NATIVE, input.offset, total}}, total, offset, length, 0xa1);

    unsigned pre_refusals = budget_refusals, pre_readiness = readiness_queries, pre_device = device_queries;
    RcVmaDependency dependency = {0};
    VkExecGraphicsScratch *grant = NULL;
    uint64_t demand = 0;
    uint64_t metadata = sizeof(GraphicsUboMerge) * GRAPHICS_UBO_MERGE_LIMIT;

    // Exercise the cold limits query and the public preparation status.
    assert(!LIM.ubo_max);
    assert(rc_admission_set_limit(&budget, RC_BUDGET_RAM, 0) == RC_ADMISSION_OK);
    assert(prepare_draw(&grant, &demand, &dependency) == VK_NOT_READY && !grant && demand);
    assert(LIM.ubo_max == MAX_BYTES && LIM.ubo_align == ALIGN && LIM.sbo_align == ALIGN / 2 &&
           device_queries == pre_device + 1);
    assert(dependency.selected && dependency.peak.amount[RC_BUDGET_RAM] == metadata &&
           dependency.peak.amount[RC_BUDGET_COMMIT] == metadata);
    assert(dependency.before.records_available && !dependency.before.available.amount[RC_BUDGET_RAM]);
    assert(!native_holds && !scratch_owner.graphics_slabs && !rc_admission_used_at(&budget, RC_BUDGET_RAM));
    assert(rc_admission_set_limit(&budget, RC_BUDGET_RAM, metadata) == RC_ADMISSION_OK);

    // Metadata now fits while the scratch receipt's incremental host charge does not.
    assert(prepare_draw(&grant, &demand, &dependency) == VK_NOT_READY && !grant &&
           demand >= OUT_OFFSET + total);
    assert(dependency.selected && dependency.peak.amount[RC_BUDGET_RAM] == sizeof(VkExecGraphicsScratch) &&
           dependency.peak.amount[RC_BUDGET_COMMIT] == sizeof(VkExecGraphicsScratch));
    assert(dependency.before.records_available && !dependency.before.available.amount[RC_BUDGET_RAM]);
    assert(!native_holds && !scratch_owner.graphics_slabs && !rc_admission_used_at(&budget, RC_BUDGET_RAM) &&
           !rc_admission_used_at(&budget, RC_BUDGET_COMMIT));
    assert(budget_refusals == pre_refusals + 2 && readiness_queries == pre_readiness + 2);
    assert(rc_admission_set_limit(&budget, RC_BUDGET_RAM, UINT64_MAX) == RC_ADMISSION_OK);

    uint32_t fragments = 7;
    assert(inline_fragments(total, NULL, 0, &fragments) == RC_REGISTRY_CAPACITY && !fragments);
    VkExecUniformUpdateFragment slice;
    selected = OTHER_MIRROR;
    assert(inline_fragments(total, &slice, 1, &fragments) == RC_REGISTRY_STALE && !fragments && !native_holds);
    VkExecGraphicsScratch wrong = plan_merge();
    assert(!wrong.ubo_merge_count && !native_holds);
    graphics_ubo_merges_release(&wrong);
    selected = NATIVE;

    dependency = (RcVmaDependency){0};
    VkExecGraphicsScratch plan = plan_checked();
    unsigned pre_creates = scratch_creates, pre_releases = scratch_releases;
    capacity_refused = 1;
    assert(graphics_scratch_claim(&recorder, plan, 0, 1, &grant, &dependency) == VK_NOT_READY &&
           dependency.selected && !grant && !native_holds && !scratch_owner.graphics_slabs);
    assert(!budget.retained.amount[RC_BUDGET_RAM] && scratch_creates == pre_creates);
    capacity_refused = 0;
    plan = plan_checked();
    remap_during_copy = 1;
    assert(graphics_scratch_claim(&recorder, plan, 0, 1, &grant, &dependency) == VK_ERROR_INITIALIZATION_FAILED);
    assert(!remap_during_copy && live_mapping == 2 && !grant && !native_holds && !scratch_owner.graphics_slabs);
    assert(!budget.retained.amount[RC_BUDGET_RAM] && scratch_creates == pre_creates + 1 &&
           scratch_releases == pre_releases + 1);
    assert(vk_usnap_resolve_at(input.address, total, ALIGN, read, NULL, NULL) == VK_USNAP_RESOLVE_MAPPING_STALE);
    live_mapping = 1;

    plan = plan_checked();
    assert(graphics_scratch_claim(&recorder, plan, 0, 1, &grant, &dependency) == VK_SUCCESS);
    assert(grant && !grant->exposed && scratch_owner.graphics_slabs);
    vk_exec_draw_graphics_scratch_finish(&grant);
    assert(!grant && !native_holds && !scratch_owner.graphics_slabs && !budget.retained.amount[RC_BUDGET_RAM]);
    assert(scratch_releases == pre_releases + 2);

    // A future writer leaves this read valid and blocks the later observation.
    RcRegistryWrite later = declare(offset + 4, 4, read.ordinal + 1);
    plan = plan_checked();
    assert(graphics_scratch_claim(&recorder, plan, 0, 1, &grant, &dependency) == VK_SUCCESS);
    graphics_payload_bound = grant;
    Publication good = {.owner = &scratch_owner};
    VkDescriptorBufferInfo refused_descriptor = {0};
    const uint8_t *scratch_bytes = NULL;
    assert(!bind_uniform(4, 0, &refused_descriptor, &scratch_bytes));
    assert(!refused_descriptor.buffer && !scratch_bytes && !grant->exposed);
    assert(bind_uniform(3, 1, &good.descriptor, &scratch_bytes));
    assert(good.descriptor.buffer == MERGED && good.descriptor.offset == OUT_OFFSET);
    assert(scratch_bytes == descriptor_bytes(good.descriptor) && grant->exposed && !recording_failed);
    expect_mixed(good, total, offset, length, 0xa1);
    assert(guest[0] == 0x19 && scratch_bytes[0] == original_byte(0));
    assert(buffers[MERGED][OUT_OFFSET - 1] == 0xe9 && buffers[MERGED][OUT_OFFSET + total] == 0xe9);
    EffectInputCapture effect = {.ex = &recorder, .stage = NVN_STAGE_VS, .read_position = read};
    assert(effect_capture_uniform(&effect, 3) && effect_input_current(&effect));
    assert(effect.uniform[3].buffer == good.descriptor.buffer && effect.uniform[3].offset == good.descriptor.offset &&
           effect.uniform[3].range == total && effect.uniform_bytes[3] == scratch_bytes && !effect.leased);
    published++;

    advance(input.read_op + 1);
    assert(!effect_input_current(&effect));
    assert(inline_fragments(total, &slice, 1, &fragments) == RC_REGISTRY_BLOCKED && !fragments && native_holds == 1);
    assert(!bind_uniform(3, 1, &refused_descriptor, &scratch_bytes));
    assert(!refused_descriptor.buffer && !scratch_bytes && recording_failed);
    OK(rc_registry_write_cancel(registry, later));

    graphics_payload_bound = NULL;
    vk_exec_draw_graphics_scratch_finish(&grant);
    assert(!grant && !native_holds && scratch_owner.graphics_slabs && !budget.retained.amount[RC_BUDGET_RAM]);
    assert(scratch_releases == pre_releases + 2);
    vk_exec_draw_update_history_end(recorder.fence);
    Pending work = {recorder.fence, complete, cancel, &good};
    if (cancel_scene) {
        finish(&work, 0, 0, 0);
        assert(!good.descriptor.buffer && !scratch_owner.graphics_slabs);
        OK(rc_registry_write_cancel(registry, output));
        assert(vk_usnap_resolve_at(input.address, total, ALIGN, vk_exec_resource_position(), &old, NULL) ==
               VK_USNAP_RESOLVE_READY);
        assert(descriptor_bytes(old)[offset] == original_byte(offset));
    } else {
        finish(&work, 0, recorder.fence, 0);
        assert(work.fence && scratch_owner.graphics_slabs);
        expect_mixed(good, total, offset, length, 0xa1);
        finish(&work, recorder.fence, recorder.fence, 0);
        assert(!good.descriptor.buffer && !scratch_owner.graphics_slabs);
        OK(rc_registry_write_cancel(registry, output));
    }
    finish(&work, recorder.fence, recorder.fence, 1);
    end();
}

/* The test's native write receipt identifies the physical destination. Equal
 * canonical backing coverage and a current mapping alone are insufficient. */
static int consume_native(uint64_t total, Publication *out) {
    VkMemSpan span;
    VkMemSpanCapture *hold = NULL;
    OK(vk_mem_span_native_input(input.address, total, 0, &span, &hold));
    RcInterval *ranges = NULL;
    uint32_t count = vk_mem_span_input_intervals(hold, input.address, total, &ranges);
    int ordered = rc_registry_read_device_buffer_at(registry, ranges, count, vk_exec_resource_position()) ==
                  RC_REGISTRY_OK;
    free(ranges);
    assert(ordered); // The registry cannot distinguish these native mirrors.
    if (span.buffer != written_buffer || !vk_mem_span_capture_current(hold, &span)) {
        vk_mem_span_capture_release(&hold);
        return 0;
    }
    *out = (Publication){.descriptor = {span.buffer, span.offset, total}, .provider = hold};
    published++;
    return 1;
}

static void native_merge(void) {
    const uint64_t total = 64, offset = 16, length = 16;
    begin(small_range(total));
    RcRegistryWrite output = declare(offset, length, input.update_op * 2 + 1);
    // Model a non-inline ordered buffer fill on the selected provider.
    for (uint64_t i = 0; i < length; i++) buffers[NATIVE][OUT_OFFSET + offset + i] = (uint8_t)(0xc1 + i);
    written_buffer = NATIVE;
    advance(input.read_op);
    assert(vk_usnap_resolve_at(input.address, total, ALIGN, vk_exec_resource_position(), NULL, NULL) ==
           VK_USNAP_RESOLVE_ORDERED_PRODUCER);
    uint8_t miss[MAX_BYTES];
    assert(upd_read_uniform(&recorder, input.address + offset, length, miss) == VK_EXEC_UNIFORM_UPDATE_NONE);
    Publication native = {0}, wrong = {0};
    selected = OTHER_MIRROR;
    assert(!consume_native(total, &wrong) && !native_holds && !wrong.descriptor.buffer);
    selected = NATIVE;
    assert(consume_native(total, &native) && native_holds == 1);
    expect_mixed(native, total, offset, length, 0xc1);
    Pending work = {recorder.fence, complete, cancel, &native};
    finish(&work, 0, recorder.fence, 0);
    assert(work.fence && native_holds == 1);
    finish(&work, 0, recorder.fence, 1); // Queue idle supports retirement, not successful execution.
    assert(!work.fence && !native_holds && !native.descriptor.buffer);
    assert(uncertain == 1);
    OK(rc_registry_write_cancel(registry, output));
    end();
}

int main(void) {
    inline_merge(small_range(32), 1);
    inline_merge(small_range(64), 0);
    // Field scene 7, program 4134 VS cbuf 3 (guest UBO 0), read ordinal 760.
    inline_merge((FixtureRange){.address = UINT64_C(0x1586ac000), .offset = UINT64_C(0x286ac000),
                                .size = 64 * 1024, .update_offset = 0x20, .update_size = 0x40,
                                .scene = 7, .update_op = 7, .read_op = 380}, 0);
    native_merge();
    assert(published == 4 && retired == 4 && completed == 2 && canceled == 2 && uncertain == 1);
    assert(scratch_creates == 9 && scratch_releases == 9 && refused == 3 && merge_copies == 6);
    assert(budget_refusals == 6 && readiness_queries == 6 && device_queries == 3);
    puts("ordered UBO: production planner, descriptor and effect bytes, 32/64-byte and 64-KiB reads, rollback and retirement passed");
    return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, default=ROOT / "runtime")
    args = parser.parse_args()
    draw = (args.runtime / "vk_exec_draw.c").read_text(encoding="utf-8")
    usnap = (args.runtime / "vk_usnap.c").read_text(encoding="utf-8")
    sync = (args.runtime / "vk_sync.c").read_text(encoding="utf-8")
    journal_start = draw.index("// Each pointer-read payload names a native inline producer")
    journal_end = draw.index("static int uniform_pointer_value(", journal_start)
    header = (args.runtime / "vk_exec.h").read_text(encoding="utf-8")
    fragment_end = header.index("} VkExecUniformUpdateFragment;") + len("} VkExecUniformUpdateFragment;")
    fragment_start = header.rindex("typedef struct {", 0, fragment_end)
    definitions_start = draw.index("typedef struct {\n    VkBuffer buf;")
    graphics_start = draw.index("struct VkExecGraphicsScratch {", definitions_start)
    graphics_end = draw.index("\n};", graphics_start) + len("\n};")
    fixture = PREFIX + header[fragment_start:fragment_end] + "\n" + draw[journal_start:journal_end]
    fixture += draw[definitions_start:graphics_end] + GRAPHICS_STUBS
    fixture += "".join(function(usnap, name) for name in (
        "first_above", "region_permission", "vk_usnap_resolve_at", "lease_region", "vk_usnap_lease_valid_at",
        "vk_usnap_drop", "host_copy", "vk_usnap_map",
    ))
    fixture += "".join(function(draw, name) for name in (
        "limits_init", "update_begin", "update_emit", "graphics_payload_align", "graphics_payload_demand_at",
        "graphics_payload_demand", "ubo_merge_find", "graphics_ubo_merge_find",
        "graphics_ubo_merge_release", "ubo_merges_release", "graphics_ubo_merges_release", "graphics_ubo_fragments_collect",
        "graphics_ubo_merge_current",
        "ubo_merge_plan", "graphics_ubo_merge_plan", "graphics_payload_fit", "graphics_payload_view", "uniform_native_descriptor",
        "uniform_native_update_descriptor", "uniform_input_refused", "uniform_buffer_descriptor",
        "effect_capture_uniform", "effect_input_current", "update_current", "graphics_unlink_owner",
        "graphics_detach", "graphics_slab_adopt", "ubo_merges_initialize", "graphics_payload_initialize", "graphics_scratch_claim",
        "vk_exec_draw_graphics_scratch_finish", "graphics_payload_plan",
        "vk_exec_draw_graphics_scratch_prepare",
    ))
    fixture += "".join(function(sync, name) for name in ("pending_disposable", "pending_dispose"))
    fixture += CASES

    cc = os.environ.get("CC") or shutil.which("clang")
    if not cc:
        raise SystemExit("Clang is required (set CC)")
    compiler = Path(shutil.which(cc) or cc).resolve()
    env = dict(os.environ, PATH=str(compiler.parent) + os.pathsep + os.environ.get("PATH", ""))
    with tempfile.TemporaryDirectory(prefix="ordered-uniform-merge-") as temporary:
        code = Path(temporary) / "check.c"
        exe = code.with_suffix(".exe") if os.name == "nt" else code.with_suffix("")
        code.write_text(fixture, encoding="utf-8")
        subprocess.run([str(compiler), "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fsanitize-trap=all", "-I" + str(args.runtime.resolve()),
                        str(code), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
