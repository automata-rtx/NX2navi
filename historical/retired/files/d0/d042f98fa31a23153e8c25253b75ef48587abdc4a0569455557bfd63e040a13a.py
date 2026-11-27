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
enum { GFX_RES_SSBO, GFX_RES_TEX, GFX_RES_IMG, GFX_RES_UBO, VK_PIPE_SUPPORT, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER };
enum { GFX_STAGE_VS, GFX_STAGE_FS, GFX_STAGE_TS, GFX_STAGE_MS, GFX_STAGE_CS };
enum { NVN_STAGE_VS, NVN_STAGE_FS, NVN_STAGE_TASK, NVN_STAGE_MESH, NVN_STAGE_CS };
enum { VK_C0_BYTES = 2048, SUPPORT_BYTES = 16, MAX_BINDINGS = 64 };
enum { OP_DRAW, OP_DRAW_IDX, OP_DRAW_IDX_IND, OP_DRAW_MESH, OP_DRAW_MESH_IND, OP_DISPATCH, OP_DISPATCH_IND, NVN_INDEX_TYPE_UNSIGNED_BYTE };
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
enum { VK_GPA_CB_SLOT = 64 };
typedef struct { int slot, cbuf_slot; } GfxShaderRes;
typedef struct { unsigned stage, count; int kind, type; const GfxShaderRes *res; } VkPipeBinding;
typedef struct {
    uint32_t n_bindings, n_sets, pool;
    VkPipelineBindPoint bind_point;
    const VkPipeBinding *bindings;
} VkPipeInfo;
typedef void GfxShader;
typedef struct { uint64_t serial; } prog_t;
typedef struct { int x, y, z; } p_dispatch;
typedef struct { const GfxShader *vs, *fs, *ts; int prim_restart; } VkPipeState;
typedef struct { int base_instance; } p_draw;
typedef struct { int base_instance, count, itype; } p_draw_idx;
typedef struct {
    uint64_t minUniformBufferOffsetAlignment, maxUniformBufferRange, maxStorageBufferRange, minStorageBufferOffsetAlignment;
} VkPhysicalDeviceLimits;
typedef struct { VkPhysicalDeviceLimits limits; } VkPhysicalDeviceProperties;
typedef struct { int phys; VkPhysicalDeviceProperties props; void *vma; } VkCtx;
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
    uint64_t capture, hits, gen, fence;
    int expected, overlapping, on, nreg;
    Reg *reg;
    Arena *arena;
    struct { RcRegistryGpuCapture read; } producer;
    RcSourceRange *permission_ranges;
    uint32_t permission_capacity;
} U;
static int permission_lock, spare_lock, pool_lock;
static void plat_mutex_lock(int *lock) {
    assert((lock == &permission_lock || lock == &spare_lock || lock == &pool_lock) && !(*lock)++);
}
static void plat_mutex_unlock(int *lock) {
    assert((lock == &permission_lock || lock == &spare_lock || lock == &pool_lock) && (*lock)-- == 1);
}
static void plat_mutex_lock_shared(int *lock) { plat_mutex_lock(lock); }
static void plat_mutex_unlock_shared(int *lock) { plat_mutex_unlock(lock); }

typedef struct { VkBuffer buffer; uint64_t offset, avail; void *alloc; int cls; } VkMemSpan;
typedef struct { uint64_t addr, size; } p_bind_buf;
typedef struct DrawCtx DrawCtx;
typedef struct VkExecGraphicsScratch VkExecGraphicsScratch;
typedef struct VkExecBufferScratchReceipt VkExecBufferScratchReceipt;
typedef struct {
    uint64_t cb, fence, resource_op, resource_next;
    int in_pass, recorded;
    const prog_t *prog;
    DrawCtx *dc;
    p_bind_buf ubo[8][18], ssbo[8][16];
} VkExec;
typedef struct { uint64_t dst, size; uint8_t data[MAX_UPDATE]; } p_update_ub;
enum { POOL_IMPORT, POOL_PHYS };
typedef struct { uint64_t publication; int kind, acc_sub; unsigned pins; } PoolRec;
typedef struct {
    VkMemSpan span;
    uint64_t mapping, address, size, mirror_incarnation;
    PoolRec *provider;
    uint32_t references;
    int native_input, input_recorded;
} VkMemSpanCapture;
typedef struct { PoolRec *pool; uint64_t mirror_incarnation; } VkMemInputProvider;
typedef struct { VkMemSpan span; VkMemSpanCapture *hold; RcInterval *writes; uint32_t count; } VkExecUpdateDestination;
typedef struct { uint64_t srcOffset, dstOffset, size; } VkBufferCopy;
typedef struct { int sType, srcAccessMask, dstAccessMask; } VkMemoryBarrier;
enum { VK_STRUCTURE_TYPE_MEMORY_BARRIER = 1, VK_ACCESS_MEMORY_WRITE_BIT = 1, VK_ACCESS_TRANSFER_READ_BIT = 2,
       VK_ACCESS_TRANSFER_WRITE_BIT = 4, VK_ACCESS_UNIFORM_READ_BIT = 8,
       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT = 1, VK_PIPELINE_STAGE_TRANSFER_BIT = 2 };
typedef struct { uint64_t fence; void (*fn)(void *); void (*cancel)(void *, int); void *arg; } Pending;

static RcRegistry *registry;
static Arena arena = {.buf = SNAPSHOT};
static Reg region;
static MemBackingCapture mapping;
static VkExec recorder;
static uint64_t live_mapping;
static VkBuffer selected, written_buffer;
static int msub = 9, host_import;
static PoolRec providers[OTHER_MIRROR + 1];
static unsigned provider_takes, merge_copy_calls, merge_barriers;
static uint64_t last_cpu_bytes;
static VkBufferCopy expected_copies[2];
static unsigned expected_copy_count;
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
    return hold->input_recorded = vk_mem_span_capture_current(hold, span);
}
#define VK_MEM_BOUND(span) do { assert((span).buffer); } while (0)

static uint32_t vk_exec_upd_top(uint32_t n) { return n; }
static RcRegistryResult vk_mem_span_native_input(uint64_t addr, uint64_t size, int clamp,
                                                 VkMemSpan *span, VkMemSpanCapture **hold) {
    assert(!clamp && !*hold && addr >= input.address && addr - input.address + size <= mapping.interval.range.size);
    *span = (VkMemSpan){selected, input.offset + addr - input.address, size, NULL, VK_MCLS_DEVICE};
    *hold = malloc(sizeof **hold);
    assert(*hold);
    **hold = (VkMemSpanCapture){.span = *span, .mapping = live_mapping, .address = addr, .size = size,
        .mirror_incarnation = host_import ? 0 : live_mapping, .provider = &providers[selected], .references = 1,
        .native_input = 1};
    native_holds++;
    return RC_REGISTRY_OK;
}
static int vk_mem_span_capture_current(const VkMemSpanCapture *hold, const VkMemSpan *span) {
    return hold && hold->mapping == live_mapping && selected == span->buffer &&
        hold->span.buffer == span->buffer && hold->span.offset == span->offset && hold->span.avail == span->avail;
}
static int span_capture_match(const VkMemSpanCapture *hold, const VkMemSpan *span) {
    return vk_mem_span_capture_current(hold, span);
}
static void vk_mem_span_capture_release(VkMemSpanCapture **owned) {
    VkMemSpanCapture *hold = *owned;
    if (!hold) return;
    assert(native_holds && hold->references);
    *owned = NULL;
    if (--hold->references) return;
    native_holds--;
    free(hold);
}
static VkMemInputProvider vk_mem_span_take_input_provider(VkMemSpanCapture **owned) {
    assert(*owned && (*owned)->input_recorded);
    VkMemInputProvider provider = {(*owned)->provider, (*owned)->mirror_incarnation};
    provider.pool->pins++;
    provider_takes++;
    vk_mem_span_capture_release(owned);
    return provider;
}
static void vk_mem_input_provider_release(VkMemInputProvider provider) {
    assert(provider.pool && provider.pool->pins);
    provider.pool->pins--;
}
static uint32_t vk_mem_span_input_intervals(const VkMemSpanCapture *hold, uint64_t addr, uint64_t size,
                                            RcInterval **out) {
    assert(!*out && addr >= hold->address && addr - hold->address <= hold->size &&
           size <= hold->size - (addr - hold->address));
    *out = malloc(sizeof **out);
    assert(*out);
    **out = (RcInterval){addr, hold->mapping, {BACKING, input.offset + addr - input.address, size}};
    return 1;
}
static int vk_mem_span_input_cpu_visible(const VkMemSpanCapture *hold) { assert(hold); return host_import; }
static int vk_mem_cpu_visible_span(const VkMemSpan *span, uint64_t address, uint64_t size) {
    assert(span && address == input.address && size == input.size);
    return host_import;
}
static void resource_effects_buffer_prepare_native(const RcInterval *ranges, uint32_t count, uint64_t address,
                                                    RcRegistryBufferLocation location) {
    assert(update_ticket.id && !update_native.native.allocation && count == 1 && ranges->address == address &&
           location.allocation == selected && location.offset == ranges->range.offset);
    update_native = (RcRegistryBufferSpan){*ranges, location};
}
static uint64_t vk_exec_recording_fence(void) { return recorder.fence; }
static void vk_exec_barrier(VkExec *ex) { assert(ex == &recorder); barriers++; ex->in_pass = 0; }
#define VK_MEM_PICK(span) do { (void)(span); abort(); } while (0)
static void note_written(VkExec *ex, uint64_t addr, uint64_t size, const VkMemSpan *span) {
    (void)ex; (void)addr; (void)size; (void)span;
    abort(); // No fallback destination.
}
static void note_buffer_written(VkExec *ex, uint64_t addr, uint64_t size, const VkMemSpan *span,
                                int visible, const RcInterval *ranges, uint32_t count) {
    assert(ex == &recorder && visible == host_import && count == 1 && ranges->address == addr &&
           ranges->range.offset == input.offset + addr - input.address && ranges->range.size == size &&
           span->buffer == selected && span->offset == input.offset + addr - input.address && barriers == 1 && !copies);
    notes++;
}
static void vkCmdCopyBuffer(uint64_t cb, VkBuffer src, VkBuffer dst, uint32_t count, const VkBufferCopy *copy) {
    assert(cb == recorder.cb && count == 1);
    if (dst == MERGED) {
        assert(src == NATIVE && merge_barriers == 1 && providers[NATIVE].pins && !recorder.in_pass);
        assert(merge_copy_calls < expected_copy_count);
        const VkBufferCopy *expected = &expected_copies[merge_copy_calls];
        assert(copy->srcOffset == expected->srcOffset && copy->dstOffset == expected->dstOffset &&
               copy->size == expected->size);
        memcpy(buffers[dst] + copy->dstOffset, buffers[src] + OUT_OFFSET + copy->srcOffset - input.offset,
               copy->size);
        merge_copy_calls++;
        return;
    }
    assert(src == STAGING && dst == selected && notes == 1 && !commits);
    assert(copy->srcOffset == ALIGN && copy->size == input.update_size);
    assert(copy->dstOffset == input.offset + input.update_offset);
    memcpy(buffers[dst] + OUT_OFFSET + (copy->dstOffset - input.offset), buffers[src] + copy->srcOffset, copy->size);
    written_buffer = dst;
    copies++;
}
static void vkCmdPipelineBarrier(uint64_t cb, int src, int dst, unsigned flags, unsigned count,
                                  const VkMemoryBarrier *barrier, unsigned nb, const void *buffers_unused,
                                  unsigned ni, const void *images_unused) {
    assert(cb == recorder.cb && !recorder.in_pass && !flags && count == 1 && !nb && !ni &&
           !buffers_unused && !images_unused && barrier->sType == VK_STRUCTURE_TYPE_MEMORY_BARRIER);
    if (!merge_barriers) {
        assert(src == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT && dst == VK_PIPELINE_STAGE_TRANSFER_BIT);
        assert(barrier->srcAccessMask == VK_ACCESS_MEMORY_WRITE_BIT && barrier->dstAccessMask == VK_ACCESS_TRANSFER_READ_BIT);
        assert(!merge_copy_calls);
    } else {
        assert(merge_barriers == 1 && merge_copy_calls == expected_copy_count);
        assert(src == VK_PIPELINE_STAGE_TRANSFER_BIT && dst == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        assert(barrier->srcAccessMask == VK_ACCESS_TRANSFER_WRITE_BIT && barrier->dstAccessMask == VK_ACCESS_UNIFORM_READ_BIT);
    }
    merge_barriers++;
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
        assert(cls == VK_MCLS_SCRATCH && size && size <= input.size);
        last_cpu_bytes = size;
        merge_copies++;
    } else assert(cls == VK_MCLS_DEVICE && use == VK_MUSE_GPU_WRITE && size && gpu_writes == 1);
}
'''


GRAPHICS_STUBS = r'''
struct CbRes {
    UpdateSlab *graphics_slabs;
    CbRes *graphics_prev, *graphics_next;
    uint64_t fence;
    VkMemInputProvider *input_providers;
    int ninput_providers, cinput_providers;
    Chunk *chunks;
    int nchunks, cchunks;
};
struct DrawCtx {
    CbRes *res;
    uint64_t res_fence;
    int pb_spoiled;
    struct { int res_valid; } B;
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
    assert(ex == &recorder && ex->dc == dc);
    if (dc->res) return dc->res;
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
static int nvn_stage_of(unsigned stage) {
    assert(stage == GFX_STAGE_VS || stage == GFX_STAGE_CS);
    return stage == GFX_STAGE_CS ? NVN_STAGE_CS : NVN_STAGE_VS;
}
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
static int find_stage(DrawCtx *draw, const void *prog, int stage, const uint8_t **ctl, const uint8_t **code,
                      uint32_t *length) {
    (void)draw; (void)prog; (void)stage; (void)ctl; (void)code; (void)length;
    abort();
}
static int ctl_nvn2(const uint8_t *ctl) { (void)ctl; abort(); }
typedef struct { void *selected_writers; } DispatchSelection;
typedef struct {
    uint32_t opcode;
    int indirect_native;
    DispatchSelection *selection;
    const VkPipeInfo *info;
    RcRegistryPosition read_position;
    const GfxShader *shader;
    const void *payload;
    VkExecBufferScratchReceipt *scratch;
} VkExecDispatch;
static const VkExecDispatch *dispatch_current;
static struct { VkExecBufferScratchReceipt *buffer_scratch; } recorded_effect, *effect_current;
static unsigned compute_placements, compute_returns;
static int dispatch_read_current(VkExec *ex, const VkExecDispatch *dispatch) {
    return ex == &recorder && !rc_registry_position_compare(dispatch->read_position, vk_exec_resource_position());
}
static int selected_storage_writers_current(const VkExec *ex, const void *selected, const VkPipeInfo *info,
                                             RcRegistryPosition read) {
    return ex == &recorder && !selected && info && !rc_registry_position_compare(read, vk_exec_resource_position());
}
static int shader_skipped(const GfxShader *shader) { assert(shader); return 0; }
static int pool_on(void) { abort(); }
static void vk_device_lost_check(VkResult result, const char *where) { assert(result != VK_ERROR_DEVICE_LOST && where); }
static void resource_core_vma_destroy_buffer(void *vma, VkBuffer buffer, VmaAllocation allocation) {
    (void)vma; (void)buffer; (void)allocation; abort();
}
static void scratch_return_chunk(void *vma, const Chunk *chunk) {
    (void)vma;
    assert(chunk->buf == MERGED && !scratch_owner.nchunks);
    compute_returns++;
}
static VkResult buffer_scratch_allocate(VkExec *ex, VkExecBufferScratchReceipt *receipt, VkExecBufferScratchWait *wait) {
    assert(ex == &recorder && receipt->demand.bytes && receipt->ubo.count == 1);
    if (capacity_refused) {
        wait->native.selected = 1;
        return VK_NOT_READY;
    }
    wait->host_peak.amount[RC_BUDGET_RAM] = wait->host_peak.amount[RC_BUDGET_COMMIT] = sizeof *receipt;
    assert(resource_core_budget_reserve(RC_BUDGET_BUFFER, 1, &wait->host_peak, &receipt->host) == RC_ADMISSION_OK);
    receipt->chunk = (Chunk){.buf = MERGED, .map = buffers[MERGED], .size = sizeof buffers[MERGED]};
    receipt->start = OUT_OFFSET;
    compute_placements++;
    return VK_SUCCESS;
}

static void c0_capture_bytes(uint8_t *c0, const VkExec *ex, int stage, const uint32_t *groups, uint32_t instance,
                             int nvn2, const uint8_t *ctl) {
    (void)c0; (void)ex; (void)stage; (void)groups; (void)instance; (void)nvn2; (void)ctl;
    abort();
}
'''


GATE_STUBS = r'''
#define VK_NULL_HANDLE 0
typedef VkBuffer VkDescriptorSet;
static unsigned publications, canceled_bindings;
static int sample_deferred;
static int vk_texture_deferred(void) { return sample_deferred; }
static void binding_manifest_cancel(VkExec *ex) { assert(ex == &recorder); canceled_bindings++; }
static int binding_manifest_prepare_pool(VkExec *ex, const VkPipeInfo *info, VkDescriptorSet *set) {
    assert(ex == &recorder && info && set && !sample_deferred);
    *set = 31;
    return 1;
}
static int twin_plan_record(VkExec *ex, void *plan) { assert(ex == &recorder && !plan); return 1; }
static void prepared_publish_images(VkExec *ex, const void *prepared) { (void)ex; (void)prepared; abort(); }
static void binding_manifest_publish(VkExec *ex) {
    assert(ex == &recorder && !sample_deferred && !effect_current->buffer_scratch->collecting &&
           effect_current->buffer_scratch->ubo_materialized && effect_current->buffer_scratch->exposed);
    publications++;
}
#define PC_END(cx, start) (void)(cx)
#define PC_COUNT(cx, id) (void)(cx)
#define PC_NOW(cx) ((uint64_t)((cx) != NULL))
#define PC_TIME(cx, id, start) (void)(start)
static void fixture_bind_dispatch(VkExec *ex, const VkPipeInfo *info) {
    DrawCtx *cx = ex->dc;
    const void *prepared = NULL;
    void *twins_to_prepare = NULL;
    VkExecBufferScratchReceipt *buffer_scratch = buffer_scratch_recording(ex);
    VkExecBufferScratchReceipt *collection __attribute__((cleanup(buffer_scratch_end_collection))) = buffer_scratch;
    collection->collecting = 1;
    VkDescriptorBufferInfo desc;
    assert(uniform_buffer_descriptor(ex, NVN_STAGE_CS, 3, input.address, input.size, ALIGN, 1, VK_MUSE_UBO,
                                     &desc, NULL) && desc.buffer == MERGED && desc.offset == OUT_OFFSET);
'''
 
CASES = r'''
typedef struct {
    VkDescriptorBufferInfo descriptor;
    CbRes *owner;
} Publication;

static void dispose(void *opaque) {
    Publication *publication = opaque;
    assert(publication->descriptor.buffer);
    CbRes *owner = publication->owner;
    assert(owner && (owner->graphics_slabs || owner->nchunks));
    if (owner->graphics_slabs) update_release(graphics_detach(owner));
    for (int i = 0; i < owner->ninput_providers; i++) vk_mem_input_provider_release(owner->input_providers[i]);
    free(owner->input_providers);
    owner->input_providers = NULL;
    owner->ninput_providers = owner->cinput_providers = 0;
    free(owner->chunks);
    owner->chunks = NULL;
    owner->nchunks = owner->cchunks = 0;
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
    U.fence = input.scene;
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
    host_import = 0;
    selected = NATIVE;
    providers[NATIVE] = (PoolRec){.publication = NATIVE, .kind = POOL_IMPORT, .acc_sub = msub};
    providers[OTHER_MIRROR] = (PoolRec){.publication = OTHER_MIRROR, .kind = POOL_IMPORT, .acc_sub = msub};
    copies = barriers = notes = commits = gpu_writes = merge_copy_calls = merge_barriers = 0;
    last_cpu_bytes = 0;
    written_buffer = 0;
}

static void end(void) {
    vk_exec_draw_update_history_end(recorder.fence);
    assert(!UPD.fence && !UPD.n && !native_holds && !scratch_owner.graphics_slabs && !scratch_owner.input_providers);
    assert(!providers[NATIVE].pins && !providers[OTHER_MIRROR].pins);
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
    assert(vk_mem_span_record_input(output.hold, &output.span));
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
    assert(!fragment->native_copy && fragment->data && !merge->native_count);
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
    assert(graphics_ubo_merge_record_native(&recorder, grant));
    assert(!merge_copy_calls && !merge_barriers && grant->native_materialized && last_cpu_bytes == total);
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

enum NativeWriter { COPY_BUFFER, CLEAR_BUFFER, COPY_THEN_INLINE, INLINE_THEN_COPY, HANDED_INLINE_THEN_COPY };
enum Retirement { UNSUBMITTED, COMPLETED, DRAINED };
static uint32_t clear_value = UINT32_C(0x44332211);

static RcRegistryWrite emit_native(enum NativeWriter writer, uint64_t offset, uint64_t size) {
    uint64_t ordinal = recorder.resource_op * 2 + 1;
    RcRegistryWrite output = declare(offset, size, ordinal);
    RcRegistryPosition written = {recorder.fence, ordinal};
    OK(rc_registry_declare_through(registry, written));
    uint8_t *dst = buffers[NATIVE] + OUT_OFFSET + offset;
    if (writer == CLEAR_BUFFER) {
        for (uint64_t i = 0; i < size; i++)
            dst[i] = (uint8_t)(clear_value >> (8 * (i % 4)));
    } else {
        for (uint64_t i = 0; i < size; i++) buffers[STAGING][ALIGN + i] = (uint8_t)(0xc1 + i);
        memcpy(dst, buffers[STAGING] + ALIGN, size);
    }
    RcRegistryBufferSpan location = {
        {input.address + offset, live_mapping, {BACKING, input.offset + offset, size}},
        {providers[NATIVE].publication, host_import ? 0 : live_mapping, input.offset + offset},
    };
    OK(rc_registry_buffer_write_record(registry, output, location, written));
    return output;
}

static void native_merge(enum NativeWriter writer, enum Retirement retirement) {
    const uint64_t total = 64, offset = 16, length = 16;
    const int handed_inline = writer == HANDED_INLINE_THEN_COPY;
    const int copy_first = writer == COPY_THEN_INLINE, inline_first = writer == INLINE_THEN_COPY || handed_inline;
    FixtureRange range = small_range(total);
    if (copy_first || inline_first) range.read_op = 3;
    if (copy_first) range.update_offset = 24;
    const uint64_t native_offset = inline_first ? 24 : offset;
    begin(range);
    host_import = handed_inline;
    memset(guest, 0x19, total);

    RcRegistryWrite output = {0}, inline_output = {0};
    if (inline_first) {
        inline_output = declare(input.update_offset, input.update_size, recorder.resource_op * 2 + 1);
        emit_inline(inline_output, input.update_offset, input.update_size);
        if (handed_inline) {
            OK(rc_registry_handoff_through(registry, (RcRegistryPosition){recorder.fence, 3}));
            OK(rc_registry_write_submit(registry, inline_output, recorder.fence));
            OK(rc_registry_write_complete(registry, inline_output, 1));
            inline_output = (RcRegistryWrite){0};
        }
        advance(2);
    }
    output = emit_native(writer, native_offset, length);
    if (copy_first) {
        advance(2);
        inline_output = declare(input.update_offset, input.update_size, recorder.resource_op * 2 + 1);
        emit_inline(inline_output, input.update_offset, input.update_size);
    }
    advance(input.read_op);
    RcRegistryPosition read = vk_exec_resource_position();
    assert(vk_usnap_resolve_at(input.address, total, ALIGN, read, NULL, NULL) == VK_USNAP_RESOLVE_ORDERED_PRODUCER);

    // A mirror with the same canonical backing has no proof for these native fragments.
    selected = OTHER_MIRROR;
    VkExecGraphicsScratch wrong = plan_merge();
    assert(!wrong.ubo_merge_count && !native_holds && !providers[OTHER_MIRROR].pins);
    graphics_ubo_merges_release(&wrong);
    selected = NATIVE;

    VkExecGraphicsScratch plan = plan_merge(), *grant = NULL;
    GraphicsUboMerge *merge = graphics_ubo_merge_find(&plan, NVN_STAGE_VS, 3, input.address, total);
    const uint64_t first_bytes = copy_first ? input.update_offset - offset : inline_first ? native_offset - offset : length;
    assert(merge && merge->fragment_count == (unsigned)(1 + copy_first + inline_first) &&
           merge->native_count == (unsigned)(1 + (inline_first && !handed_inline)) && merge->gap_count == 2);
    const GraphicsUboFragment *first = &merge->fragments[0];
    assert(first->offset == offset && first->bytes == first_bytes && first->output.ordinal == 3);
    if (handed_inline) {
        // The host-writable prefix crossed native handoff. Its immutable command
        // payload supplies only the surviving clipped bytes at the original offset.
        assert(!first->native_copy && first->data);
        const uint8_t *data = first->data;
        assert(data[0] == 0xa1 && data[first_bytes - 1] == (uint8_t)(0xa1 + first_bytes - 1));
        expected_copies[0] = (VkBufferCopy){input.offset + native_offset, OUT_OFFSET + native_offset, length};
    } else {
        assert(first->native_copy && !first->data && first->source_offset == input.offset + offset);
        expected_copies[0] = (VkBufferCopy){input.offset + offset, OUT_OFFSET + offset, first_bytes};
    }
    expected_copy_count = 1;
    if (copy_first) {
        const GraphicsUboFragment *fragment = &merge->fragments[1];
        assert(!fragment->native_copy && fragment->data && fragment->offset == input.update_offset &&
               fragment->bytes == input.update_size && fragment->output.ordinal == 5);
    } else if (inline_first) {
        const GraphicsUboFragment *fragment = &merge->fragments[1];
        assert(fragment->native_copy && !fragment->data && fragment->offset == native_offset &&
               fragment->bytes == length && fragment->output.ordinal == 5);
        if (!handed_inline) {
            expected_copies[1] = (VkBufferCopy){input.offset + native_offset, OUT_OFFSET + native_offset, length};
            expected_copy_count = 2;
        }
    }
    const uint64_t copied = handed_inline ? length : first_bytes + (inline_first ? length : 0);
    GraphicsUboFragment too_short;
    uint32_t fragment_count = 99;
    assert(graphics_ubo_fragments_collect(&recorder, merge, &too_short, 0, &fragment_count) ==
           RC_REGISTRY_CAPACITY && !fragment_count);
    RcVmaDependency dependency = {0};
    assert(graphics_scratch_claim(&recorder, plan, 0, 1, &grant, &dependency) == VK_SUCCESS && grant);
    assert(native_holds == 1 && !grant->exposed && !grant->native_materialized && last_cpu_bytes == total - copied);
    assert(buffers[MERGED][expected_copies[0].dstOffset] == 0xe9);
    graphics_payload_bound = grant;
    VkDescriptorBufferInfo unmaterialized = {0};
    const uint8_t *unmaterialized_bytes = buffers[MERGED];
    assert(!bind_uniform(3, 0, &unmaterialized, &unmaterialized_bytes));
    assert(!unmaterialized.buffer && !unmaterialized_bytes && !grant->exposed && !recording_failed);
    graphics_payload_bound = NULL;

    unsigned transfer_count = provider_takes;
    recorder.in_pass = 1;
    assert(!graphics_ubo_merge_record_native(&recorder, grant));
    assert(!merge_copy_calls && !merge_barriers && !grant->exposed && provider_takes == transfer_count);
    recorder.in_pass = 0;
    assert(graphics_ubo_merge_record_native(&recorder, grant));
    assert(grant->exposed && grant->native_materialized && provider_takes == transfer_count + 1);
    assert(merge_copy_calls == expected_copy_count && merge_barriers == 2 && native_holds == 1 &&
           scratch_owner.ninput_providers == 1 && providers[NATIVE].pins == 1);
    assert(graphics_ubo_merge_record_native(&recorder, grant));
    assert(merge_copy_calls == expected_copy_count && merge_barriers == 2 && provider_takes == transfer_count + 1);

    graphics_payload_bound = grant;
    Publication good = {.owner = &scratch_owner};
    const uint8_t *cpu_bytes = buffers[MERGED];
    assert(bind_uniform(3, 1, &good.descriptor, &cpu_bytes) && !cpu_bytes);
    assert(good.descriptor.buffer == MERGED && good.descriptor.offset == OUT_OFFSET && good.descriptor.range == total);
    EffectInputCapture effect = {.ex = &recorder, .stage = NVN_STAGE_VS, .read_position = read};
    assert(!effect_capture_uniform(&effect, 3) && !effect.uniforms);
    const uint8_t *actual = descriptor_bytes(good.descriptor);
    for (uint64_t i = 0; i < total; i++) {
        uint8_t want = original_byte(i);
        if (inline_first && i >= input.update_offset && i - input.update_offset < input.update_size)
            want = (uint8_t)(0xa1 + i - input.update_offset);
        if (i >= native_offset && i - native_offset < length)
            want = writer == CLEAR_BUFFER ? (uint8_t)(clear_value >> (8 * ((i - native_offset) % 4))) :
                                            (uint8_t)(0xc1 + i - native_offset);
        if (copy_first && i >= input.update_offset && i - input.update_offset < input.update_size)
            want = (uint8_t)(0xa1 + i - input.update_offset);
        assert(actual[i] == want);
    }
    assert(buffers[MERGED][OUT_OFFSET - 1] == 0xe9 && buffers[MERGED][OUT_OFFSET + total] == 0xe9);
    published++;

    graphics_payload_bound = NULL;
    vk_exec_draw_graphics_scratch_finish(&grant);
    assert(!grant && !native_holds && scratch_owner.graphics_slabs && providers[NATIVE].pins == 1);
    vk_exec_draw_update_history_end(recorder.fence);
    Pending work = {recorder.fence, complete, cancel, &good};
    if (retirement == UNSUBMITTED) {
        finish(&work, 0, 0, 0);
    } else {
        finish(&work, 0, recorder.fence, 0);
        assert(work.fence && scratch_owner.graphics_slabs && providers[NATIVE].pins == 1);
        if (retirement == COMPLETED)
            finish(&work, recorder.fence, recorder.fence, 0);
        else
            finish(&work, 0, recorder.fence, 1);
    }
    assert(!work.fence && !scratch_owner.graphics_slabs && !good.descriptor.buffer && !providers[NATIVE].pins);
    finish(&work, recorder.fence, recorder.fence, 1);
    OK(rc_registry_write_cancel(registry, output));
    if (inline_output.id) OK(rc_registry_write_cancel(registry, inline_output));
    end();
}


static const uint8_t gpa_first[] = {0xf1, 0xf2, 0xf3, 0xf4};
static const uint8_t gpa_second[] = {0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8};
static const struct { uint64_t offset, bytes; const uint8_t *data; } gpa_stores[] = {
    {8, sizeof gpa_first, gpa_first}, {44, sizeof gpa_second, gpa_second},
};

static RcRegistryBufferSpan gpa_store_span(unsigned index) {
    const uint64_t offset = gpa_stores[index].offset;
    return (RcRegistryBufferSpan){
        {input.address + offset, live_mapping, {BACKING, input.offset + offset, gpa_stores[index].bytes}},
        {providers[NATIVE].publication, live_mapping, input.offset + offset},
    };
}

static void gpa_store_tickets(RcRegistryPosition output, RcRegistryWrite tickets[2]) {
    for (unsigned i = 0; i < 2; ++i)
        tickets[i] = declare(gpa_stores[i].offset, gpa_stores[i].bytes, output.ordinal);
    OK(rc_registry_declare_through(registry, output));
}

static RcRegistryResult gpa_native_winners(RcRegistryBufferFragment *fragments, uint32_t capacity, uint32_t *count) {
    VkMemSpan span;
    VkMemSpanCapture *hold = NULL;
    OK(vk_mem_span_native_input(input.address, input.size, 0, &span, &hold));
    RcRegistryResult result = vk_usnap_buffer_fragments(hold, &span, input.address, input.size,
        vk_exec_resource_position(), NULL, 0, fragments, capacity, count);
    vk_mem_span_capture_release(&hold);
    return result;
}

static void expect_snapshot_bytes(VkDescriptorBufferInfo descriptor) {
    const uint8_t *bytes = descriptor_bytes(descriptor);
    for (uint64_t i = 0; i < input.size; ++i) assert(bytes[i] == original_byte(i));
}


static void compute_store_bind(unsigned opcode, VkDescriptorBufferInfo original) {
    static const VkPipeBinding bindings[] = {
        {.kind=GFX_RES_UBO, .stage=GFX_STAGE_CS, .type=VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .res=&shader_ubo},
        {.kind=GFX_RES_SSBO, .stage=GFX_STAGE_CS, .res=&shader_ubo},
    };
    const VkPipeInfo info = {.bind_point=VK_PIPELINE_BIND_POINT_COMPUTE, .n_bindings=2, .bindings=bindings};
    const prog_t program = {.serial=4134};
    const p_dispatch payload = {256, 1, 1};
    DispatchSelection selection = {0};
    VkExecDispatch dispatch = {.opcode=opcode, .selection=&selection, .info=&info, .shader=(const GfxShader *)1,
        .payload=&payload, .read_position=vk_exec_resource_position()};
    recorder.prog = &program;
    recorder.in_pass = 0;
    recorder.ubo[NVN_STAGE_CS][0] = (p_bind_buf){input.address,input.size};
    assert(!buffer_scratch_fixed_dispatch(&info));
    const unsigned placed = compute_placements, returned = compute_returns;
    VkExecBufferScratchWait wait;
    const RcRegistryPosition output = {dispatch.read_position.scene, dispatch.read_position.ordinal + 1};
    capacity_refused = 1;
    assert(vk_exec_draw_buffer_scratch_prepare(&recorder, &dispatch, &wait) == VK_EXEC_SCRATCH_NEED_CAPACITY);
    assert(!dispatch.scratch && !native_holds && wait.native.selected && !merge_copy_calls);
    capacity_refused = 0;
    assert(vk_exec_draw_buffer_scratch_prepare(&recorder, &dispatch, &wait) == VK_EXEC_SCRATCH_READY);
    assert(dispatch.scratch && native_holds == 1 && !scratch_owner.nchunks && !merge_copy_calls);
    buffer_scratch_cancel(&dispatch.scratch);
    assert(!dispatch.scratch && !native_holds && compute_returns == returned + 1);
    assert(vk_exec_draw_buffer_scratch_prepare(&recorder, &dispatch, &wait) == VK_EXEC_SCRATCH_READY);
    assert(compute_placements == placed + 2 && dispatch.scratch->ubo.count == 1 && !graphics_payload_bound);
    assert(!rc_registry_position_compare(dispatch.scratch->read, dispatch.read_position));
    assert(dispatch.scratch->ubo.entries[0].stage == NVN_STAGE_CS && dispatch.scratch->ubo.entries[0].native_count == 2);
    assert(last_cpu_bytes == input.size - sizeof gpa_first - sizeof gpa_second);

    effect_current = &recorded_effect;
    effect_current->buffer_scratch = buffer_scratch_adopt(&dispatch.scratch, &recorder, opcode, dispatch.payload,
                                                         dispatch.shader, output);
    assert(!dispatch.scratch && effect_current->buffer_scratch);
    dispatch_current = &dispatch;
    VkDescriptorBufferInfo desc = {0};
    assert(!uniform_buffer_descriptor(&recorder, NVN_STAGE_CS, 3, input.address, input.size, ALIGN, 0,
                                      VK_MUSE_UBO, &desc, NULL));
    recorder.ubo[NVN_STAGE_CS][0].addr++;
    assert(!dispatch_materialize_ubo_merges(&recorder, &info) && !merge_copy_calls);
    recorder.ubo[NVN_STAGE_CS][0].addr--;
    const unsigned prior_pubs = publications, prior_cancels = canceled_bindings;
    const unsigned prior_return = compute_returns;
    sample_deferred = 1;
    fixture_bind_dispatch(&recorder, &info);
    assert(!effect_current->buffer_scratch->collecting && !effect_current->buffer_scratch->exposed &&
           !merge_copy_calls && !scratch_owner.nchunks && !providers[NATIVE].pins &&
           publications == prior_pubs && canceled_bindings == prior_cancels + 1);
    buffer_scratch_cancel(&effect_current->buffer_scratch);
    assert(!native_holds && compute_returns == prior_return + 1);
    dispatch_current = NULL;
    sample_deferred = 0;
    assert(!rc_registry_position_compare(dispatch.read_position, vk_exec_resource_position()));
    assert(vk_exec_draw_buffer_scratch_prepare(&recorder, &dispatch, &wait) == VK_EXEC_SCRATCH_READY);
    effect_current->buffer_scratch = buffer_scratch_adopt(&dispatch.scratch, &recorder, opcode, dispatch.payload,
                                                         dispatch.shader, output);
    dispatch_current = &dispatch;
    fixture_bind_dispatch(&recorder, &info);
    assert(merge_copy_calls == 2 && merge_barriers == 2 && publications == prior_pubs + 1);
    assert(dispatch_materialize_ubo_merges(&recorder, &info) && merge_copy_calls == 2 && scratch_owner.nchunks == 1);
    const uint8_t *cpu_bytes = buffers[MERGED];
    Publication merged = {.owner=&scratch_owner};
    assert(uniform_buffer_descriptor(&recorder, NVN_STAGE_CS, 3, input.address, input.size, ALIGN, 1,
                                    VK_MUSE_UBO, &merged.descriptor, &cpu_bytes));
    assert(!cpu_bytes && merged.descriptor.buffer == MERGED && merged.descriptor.offset == OUT_OFFSET &&
           merged.descriptor.range == input.size);
    const uint8_t *actual = descriptor_bytes(merged.descriptor);
    for (uint64_t i = 0; i < input.size; ++i) {
        uint8_t expected = original_byte(i);
        for (unsigned j = 0; j < 2; ++j)
            if (i >= gpa_stores[j].offset && i - gpa_stores[j].offset < gpa_stores[j].bytes)
                expected = gpa_stores[j].data[i - gpa_stores[j].offset];
        assert(actual[i] == expected);
    }
    expect_snapshot_bytes(original);
    buffer_scratch_cancel(&effect_current->buffer_scratch);
    effect_current = NULL;
    dispatch_current = NULL;
    assert(!native_holds && providers[NATIVE].pins == 1 && scratch_owner.nchunks == 1 &&
           compute_returns == returned + 2);
    Pending owner = {recorder.fence, complete, cancel, &merged};
    finish(&owner, 0, recorder.fence, 0);
    assert(owner.fence && providers[NATIVE].pins == 1 && scratch_owner.nchunks == 1);
    if (opcode == OP_DISPATCH_IND) finish(&owner, 0, recorder.fence, 1);
    else finish(&owner, recorder.fence, recorder.fence, 0);
    assert(!owner.fence && !providers[NATIVE].pins && !scratch_owner.nchunks);
}

static void gpa_store_merge(unsigned compute) {
    begin(small_range(64));
    VkDescriptorBufferInfo original = {0};
    assert(bind_uniform(3, 1, &original, NULL) && original.buffer == SNAPSHOT);
    expect_snapshot_bytes(original);
    const RcRegistryPosition output = {recorder.fence, recorder.resource_op * 2 + 1};
    RcRegistryWrite tickets[2];
    gpa_store_tickets(output, tickets);

    // Model the canonical boundary after exact mandatory GPA stores actually emit.
    // One native completion publishes two independent pieces at the dispatch's output.
    for (unsigned i = 0; i < 2; ++i) {
        RcRegistryBufferSpan span = gpa_store_span(i);
        assert(rc_registry_buffer_write_record(registry, tickets[i], span, (RcRegistryPosition){output.scene, 1}) ==
               RC_REGISTRY_STALE);
        memcpy(buffers[NATIVE] + OUT_OFFSET + gpa_stores[i].offset, gpa_stores[i].data, gpa_stores[i].bytes);
        OK(rc_registry_buffer_write_record(registry, tickets[i], span, output));
    }
    OK(rc_registry_handoff_through(registry, output));
    for (unsigned i = 0; i < 2; ++i) {
        OK(rc_registry_write_submit(registry, tickets[i], recorder.fence));
        OK(rc_registry_write_complete(registry, tickets[i], 1));
    }

    RcRegistryStats settled = rc_registry_stats(registry);
    assert(!settled.writer_pending && !settled.writer_submitted && !settled.writer_foreign);

    // Neither current guest bytes nor arbitrary bytes adjacent to the native
    // outputs belong to this queued read. The unchanged gaps use the old arena.
    memset(guest + 12, 0x19, 32);
    memset(buffers[NATIVE] + OUT_OFFSET + 12, 0xf7, 32);
    advance(input.read_op);
    const RcRegistryPosition read = vk_exec_resource_position();
    assert(!UPD.n && vk_usnap_resolve_at(input.address, input.size, ALIGN, read, NULL, NULL) ==
           VK_USNAP_RESOLVE_SOURCE_ADVANCED);
    RcRegistryBufferFragment winners[2];
    uint32_t count = 99;
    OK(gpa_native_winners(winners, 2, &count));
    assert(count == 2);
    for (unsigned i = 0; i < 2; ++i) {
        const RcInterval part = winners[i].interval;
        assert(!rc_registry_position_compare(winners[i].output, output));
        assert(part.address == input.address + gpa_stores[i].offset && part.mapping == live_mapping);
        assert(part.range.backing == BACKING && part.range.offset == input.offset + gpa_stores[i].offset &&
               part.range.size == gpa_stores[i].bytes);
    }

    // Same logical backing through a different native mirror supplies no exact fragment.
    selected = OTHER_MIRROR;
    assert(gpa_native_winners(winners, 2, &count) == RC_REGISTRY_BLOCKED && !count && !native_holds);
    VkExecGraphicsScratch wrong = plan_merge();
    assert(!wrong.ubo_merge_count && !native_holds);
    VkDescriptorBufferInfo refused_descriptor = {0};
    assert(!bind_uniform(3, 0, &refused_descriptor, NULL) && !refused_descriptor.buffer && !recording_failed);
    graphics_ubo_merges_release(&wrong);
    selected = NATIVE;

    // Matching allocation and canonical coverage still cannot excuse the wrong native offset or incarnation.
    RcRegistryBufferSpan demand = {mapping.interval, {providers[NATIVE].publication, live_mapping, input.offset + 4}};
    assert(rc_registry_gpu_capture_buffer_fragments(registry, U.producer.read, &demand, 1, read,
                                                    winners, 2, &count) == RC_REGISTRY_BLOCKED && !count);
    demand.native.offset = input.offset;
    demand.native.incarnation++;
    assert(rc_registry_gpu_capture_buffer_fragments(registry, U.producer.read, &demand, 1, read,
                                                    winners, 2, &count) == RC_REGISTRY_BLOCKED && !count);

    VkExecGraphicsScratch stale = plan_merge();
    GraphicsUboMerge *merge = graphics_ubo_merge_find(&stale, NVN_STAGE_VS, 3, input.address, input.size);
    assert(merge && native_holds == 1);
    live_mapping++;
    assert(!graphics_ubo_merge_current(&recorder, merge));
    assert(vk_usnap_resolve_at(input.address, input.size, ALIGN, read, NULL, NULL) == VK_USNAP_RESOLVE_MAPPING_STALE);
    graphics_payload_bound = &stale;
    assert(!bind_uniform(3, 0, &refused_descriptor, NULL) && !refused_descriptor.buffer && !recording_failed);
    graphics_payload_bound = NULL;
    graphics_ubo_merges_release(&stale);
    assert(!native_holds);
    live_mapping--;

    VkExecGraphicsScratch plan = plan_merge(), *grant = NULL;
    merge = graphics_ubo_merge_find(&plan, NVN_STAGE_VS, 3, input.address, input.size);
    assert(merge && merge->native_count == 2 && merge->fragment_count == 2 && merge->gap_count == 3);
    for (unsigned i = 0; i < 2; ++i) {
        const uint64_t offset = gpa_stores[i].offset;
        assert(merge->fragments[i].offset == offset && merge->fragments[i].bytes == gpa_stores[i].bytes &&
               merge->fragments[i].source_offset == input.offset + offset &&
               !rc_registry_position_compare(merge->fragments[i].output, output));
        expected_copies[i] = (VkBufferCopy){input.offset + offset, OUT_OFFSET + offset, gpa_stores[i].bytes};
    }
    expected_copy_count = 2;
    if (compute) {
        graphics_ubo_merges_release(&plan);
        compute_store_bind(compute, original);
        end();
        return;
    }
    RcVmaDependency dependency = {0};
    assert(graphics_scratch_claim(&recorder, plan, 0, 1, &grant, &dependency) == VK_SUCCESS && grant);
    assert(last_cpu_bytes == input.size - sizeof gpa_first - sizeof gpa_second);
    recorder.in_pass = 0;
    assert(graphics_ubo_merge_record_native(&recorder, grant) && merge_copy_calls == 2 && merge_barriers == 2);
    graphics_payload_bound = grant;
    Publication merged = {.owner = &scratch_owner};
    const uint8_t *cpu_bytes = buffers[MERGED];
    assert(bind_uniform(3, 1, &merged.descriptor, &cpu_bytes) && !cpu_bytes && merged.descriptor.buffer == MERGED);
    assert(merged.descriptor.offset == OUT_OFFSET && merged.descriptor.range == input.size);
    const uint8_t *actual = descriptor_bytes(merged.descriptor);
    for (uint64_t i = 0; i < input.size; ++i) {
        uint8_t expected = original_byte(i);
        for (unsigned j = 0; j < 2; ++j)
            if (i >= gpa_stores[j].offset && i - gpa_stores[j].offset < gpa_stores[j].bytes)
                expected = gpa_stores[j].data[i - gpa_stores[j].offset];
        assert(actual[i] == expected);
    }
    assert(guest[12] == 0x19 && buffers[NATIVE][OUT_OFFSET + 12] == 0xf7 && actual[12] == original_byte(12));
    expect_snapshot_bytes(original);
    graphics_payload_bound = NULL;
    vk_exec_draw_graphics_scratch_finish(&grant);
    assert(!grant && !native_holds && providers[NATIVE].pins == 1);
    Pending owner = {recorder.fence, complete, cancel, &merged};
    finish(&owner, 0, recorder.fence, 0);
    assert(owner.fence && providers[NATIVE].pins == 1);
    finish(&owner, recorder.fence, recorder.fence, 0);
    assert(!owner.fence && !providers[NATIVE].pins);
    end();
}

static void gpa_store_canceled(int recorded) {
    begin(small_range(64));
    const RcRegistryPosition output = {recorder.fence, recorder.resource_op * 2 + 1};
    RcRegistryWrite tickets[2];
    gpa_store_tickets(output, tickets);
    // The recorded variant models a command queued for native execution
    // whose submission is subsequently canceled.
    if (recorded)
        for (unsigned i = 0; i < 2; ++i)
            OK(rc_registry_buffer_write_record(registry, tickets[i], gpa_store_span(i), output));

    advance(input.read_op);
    RcRegistryBufferFragment winners[2];
    uint32_t count = 99;
    RcRegistryResult result = gpa_native_winners(winners, 2, &count);
    if (recorded) assert(result == RC_REGISTRY_OK && count == 2);
    else assert(result == RC_REGISTRY_BLOCKED && !count);
    for (unsigned i = 0; i < 2; ++i) OK(rc_registry_write_cancel(registry, tickets[i]));
    OK(gpa_native_winners(winners, 2, &count));
    assert(!count && !native_holds && !merge_copy_calls && !providers[NATIVE].pins);
    VkExecGraphicsScratch no_merge = plan_merge();
    assert(!no_merge.ubo_merge_count && !no_merge.ubo_merges);
    VkDescriptorBufferInfo original = {0};
    assert(bind_uniform(3, 1, &original, NULL) && original.buffer == SNAPSHOT);
    expect_snapshot_bytes(original);
    end();
}

int main(void) {
    inline_merge(small_range(32), 1);
    inline_merge(small_range(64), 0);
    // Field scene 7, program 4134 VS cbuf 3 (guest UBO 0), read ordinal 760.
    inline_merge((FixtureRange){.address = UINT64_C(0x1586ac000), .offset = UINT64_C(0x286ac000),
                                .size = 64 * 1024, .update_offset = 0x20, .update_size = 0x40,
                                .scene = 7, .update_op = 7, .read_op = 380}, 0);
    native_merge(COPY_BUFFER, UNSUBMITTED);
    native_merge(CLEAR_BUFFER, COMPLETED);
    native_merge(COPY_THEN_INLINE, DRAINED);
    native_merge(INLINE_THEN_COPY, COMPLETED);
    native_merge(HANDED_INLINE_THEN_COPY, COMPLETED);
    assert(published == 8 && retired == 8 && completed == 5 && canceled == 3 && uncertain == 1);
    assert(scratch_creates == 14 && scratch_releases == 14 && refused == 3 && merge_copies == 11);
    assert(budget_refusals == 6 && readiness_queries == 6 && device_queries == 8);
    puts("ordered UBO: exact inline and native fragments, mixed copy/clear bytes, capacity rollback and pinned retirement passed");
    puts("compute/sample gate: provisional descriptors, deferred cancel, one same-read replan and one native copy batch passed");
    gpa_store_merge(0);
    gpa_store_merge(OP_DISPATCH);
    gpa_store_merge(OP_DISPATCH_IND);
    gpa_store_canceled(0);
    gpa_store_canceled(1);
    puts("GPA to USnap: two settled exact stores, immutable gaps, donor identity and unissued cancellation passed");
    return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, default=ROOT / "runtime")
    parser.add_argument("--draw", type=Path)
    args = parser.parse_args()
    draw = (args.draw or args.runtime / "vk_exec_draw.c").read_text(encoding="utf-8")
    usnap = (args.runtime / "vk_usnap.c").read_text(encoding="utf-8")
    memory = (args.runtime / "vk_memory.c").read_text(encoding="utf-8")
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
    wait_start = header.index("typedef enum {\n    VK_EXEC_SCRATCH_PASS")
    wait_end = header.index("} VkExecBufferScratchWait;", wait_start) + len("} VkExecBufferScratchWait;")
    fixture += draw[definitions_start:graphics_end] + "\n" + header[wait_start:wait_end] + "\n" + GRAPHICS_STUBS
    memory_header = (args.runtime / "vk.h").read_text(encoding="utf-8")
    fixture += re.search(r"^typedef struct \{[^{}]*\} VkMemBufferInlineProof;", memory_header, re.M).group() + "\n"
    fixture += "".join(function(memory, name) for name in (
        "vk_mem_span_capture_retain", "vk_mem_span_buffer_location", "vk_mem_span_buffer_fragments",
    ))
    fixture += "".join(function(usnap, name) for name in (
        "first_above", "region_permission", "vk_usnap_resolve_at", "lease_region", "vk_usnap_lease_valid_at",
        "vk_usnap_drop", "host_copy", "vk_usnap_map", "vk_usnap_buffer_fragments",
    ))
    fixture += "".join(function(draw, name) for name in (
        "grow", "vk_exec_record_native_input_provider", "limits_init", "update_begin", "update_emit",
        "graphics_payload_align", "graphics_payload_demand_at",
        "graphics_payload_demand", "ubo_merge_find", "graphics_ubo_merge_find",
        "graphics_ubo_merge_release", "ubo_merges_release", "graphics_ubo_merges_release", "graphics_ubo_fragments_collect",
        "graphics_ubo_merge_current",
        "ubo_merge_plan", "graphics_ubo_merge_plan", "graphics_payload_fit", "graphics_payload_view", "uniform_native_descriptor",
        "uniform_native_update_descriptor", "uniform_input_refused",
        "buffer_scratch_view", "buffer_scratch_borrowed", "buffer_scratch_recording", "buffer_scratch_expose", "buffer_scratch_end_collection", "buffer_scratch_cancel",
        "buffer_scratch_adopt", "compute_ubo_merges_current", "uniform_buffer_descriptor",
        "effect_capture_uniform", "effect_input_current", "update_current", "graphics_unlink_owner",
        "graphics_detach", "graphics_slab_adopt", "ubo_merges_initialize", "graphics_payload_initialize",
        "ubo_merges_record_native", "graphics_ubo_merge_record_native", "dispatch_materialize_ubo_merges",
        "graphics_scratch_claim",
        "vk_exec_draw_graphics_scratch_finish", "graphics_payload_plan",
        "vk_exec_draw_graphics_scratch_prepare", "buffer_scratch_fixed_dispatch", "vk_exec_draw_buffer_scratch_prepare",
    ))
    fixture += "".join(function(sync, name) for name in ("pending_disposable", "pending_dispose"))
    bind = function(draw, "bind_resources")
    pool = bind.index("    VkDescriptorSet pool = VK_NULL_HANDLE;")
    collection_end = bind.rindex("    if (vk_texture_deferred() || vk_exec_recording_failed())", 0, pool)
    publish_end = bind.index("    binding_manifest_publish(ex);", collection_end) + len("    binding_manifest_publish(ex);")
    gate = bind[collection_end:publish_end]
    fixture += GATE_STUBS + gate + "\n}\n" + CASES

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
