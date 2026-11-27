// Transfers of the Vulkan op-stream replay: buffer and texture copies, texture
// clears, event signals, counter reports and conditional rendering. vk_exec.c calls vk_exec_op_xfer for these ops.
//
// Buffers are guest memory: vk_mem_resolve maps an address to the VkBuffer behind its pool, textures are the vk_texture.c images
// (linear texel layout, GENERAL layout; block-linear storage is only converted when a mirrored texture is uploaded). So a
// copy is one Vulkan transfer command and the pitch of a buffer side comes from the payload (OP_COPY_STRIDE or the
// tight row). Every copy ends the open pass and starts with a full barrier. Destinations: an image is marked
// GPU-written at record time; a CPU-visible buffer range is reported to vk_gpu_written once the GPU is done (write
// watch does not see GPU writes, textures stored there re-upload).
//
// Events and counters are CPU-visible side effects. Their values go into guest memory on the completion thread through
// vk_completion_add, in submit order, as gfx_null.c does: event WRITE / ADD, counter {0, timestamp} for every type but
// samples passed. A timestamp report puts 0 in the counter word: NX2NAVI gates its clears on two such words being unequal.
//
// Samples passed (NVN_COUNTER_TYPE_SAMPLES_PASSED) is a running count on the queue: RESET_COUNTER zeroes it, every
// draw after it adds the samples that passed the depth and stencil tests, REPORT_COUNTER writes the running value.
// NX2NAVI resets and reports it 3 to 8 times a frame in the field and its CPU reads the results back (f_70010c3298); a 0
// there culls what the query tested. The replay counts with Vulkan occlusion queries ("occlusion counts" below).
//
// Conditional rendering is a CPU-side skip, not VK_EXT_conditional_rendering: the extension compares one 32-bit word
// with zero, NVN compares the counter words at addr and addr + 16. The condition is evaluated when the op is recorded
// from guest memory; a counter reported by an earlier submission that is not done yet counts as 0 if it is a timestamp,
// as unknown if it is samples passed. An unknown count renders: the report usually sits in the command buffer being
// recorded, so its value cannot be waited for, and the word in memory still holds an older query's count. Rendering
// costs at most the work the condition would have saved; in the field
// NX2NAVI conditions only on timestamp reports. The condition sets VkExec.render_disabled, which vk_exec.c honours for
// clears and vk_exec_draw.c for draws and dispatches. A condition that cannot be read (address outside every pool)
// renders.
// Copies and CLEAR_TEX are not conditional.
//
// Contains code Copyright (c) 2026 jhaizhou, Copyright (c) 2026 Peiikai (MIT; see THIRD_PARTY_NOTICES.md).
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "platform/platform.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_tex.h"
#include "tex.h"
#include "vk.h"
#include "vk_present_source.h"
#include "vk_exec.h"
#include "vk_fallback_report.h"
#include "vk_native_custody.h"
#include "depth_alias_observer.h"
#include "vk_gpu_output_observer.h"
#include "vk_dlaa.h"
#include "resource_core_registry.h"
#include "resource_image_write.h"
#include "resource_command_effects.h"
#include "mem_import_backing.h"
#include "vk_regular_buffer.h"
#include "vk_regular_device_buffer.h"
#include "vk_regular_device_result.inc"
#include "vk_regular_device_draw.inc"


#include "vk_copy_buffer_image.h"

enum { W_FORMAT, W_REGION, W_BUFFER, W_OVERLAP, W_COPY, W_CLEAR, W_QUERY, W_COUNT };

static void warn_once(int key, const char *fmt, ...) {
    static volatile int32_t seen[W_COUNT];
    if (__atomic_exchange_n(&seen[key], 1, __ATOMIC_RELAXED)) return;
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    rt_log("vk: %s (logged once)", msg);
}

static uint32_t max1(uint32_t v) { return v ? v : 1; }

// ---- completion callbacks (completion thread)

typedef struct {
    uint64_t addr, size, fence;
    int back, gpu_only, cpu_visible;
    RcRegistryWrite authority;
} Range;   // back: written into a VRAM mirror (vk_mem_mirrored)

static void guest_written_apply(Range *r) {
    if (r->authority.id) {
        rc_registry_write_submit(rc_registry_runtime(), r->authority, r->fence);
        // Execution completion does not establish visibility through lazy mirrors or later shadow callbacks.
        rc_registry_write_complete(rc_registry_runtime(), r->authority, r->cpu_visible);
    }
    if (!r->gpu_only) {
        if (r->back) vk_gpu_written_back(r->addr, r->size);
        else vk_gpu_written(r->addr, r->size);
    }
}

static void guest_written_cb(void *arg) {
    guest_written_apply(arg);
    free(arg);
}

static void guest_written_abandon(Range *r, int may_have_executed) {
    if (r->authority.id) rc_registry_write_abandon(rc_registry_runtime(), r->authority, may_have_executed);
}

static void guest_written_cancel(void *arg, int may_have_executed) {
    guest_written_abandon(arg, may_have_executed);
    free(arg);
}

// Reserve exact resolved destination segments before recording the command. Callers perform all fallible checks
// first, then record and attach completion without an intervening return. An unbacked tail is never reported written.
static int prepare_gpu_write(Range *r, uint64_t addr, uint64_t size, const VkMemSpan *span,
                              ResourceRawReadback *readback, int exact_range, int image_transfer) {
    *r = (Range){.addr = addr, .size = size, .back = vk_mem_mirrored(addr, size), .gpu_only = nvn_gpu_only(addr),
        .cpu_visible = exact_range && vk_mem_cpu_visible_span(span, addr, size)};
    if (readback) {
        r->cpu_visible = 0;
        if (readback->owner) {
            int prepared = image_transfer ? resource_effects_buffer_prepare_image_readback(addr, size, readback) :
                                           resource_effects_buffer_prepare_readback(addr, size, readback);
            if (prepared) return 1;
            readback->release(readback->owner);
            *readback = (ResourceRawReadback){0};
        }
    }
    if (!resource_effects_buffer_prepare(addr,size,r->cpu_visible))
        rc_registry_write_begin(rc_registry_runtime(), (RcSourceRange){1, addr, size}, RC_REGISTRY_BUFFER, &r->authority);
    return 0;
}

static Range *begin_gpu_write_qualified(uint64_t addr, uint64_t size, const VkMemSpan *span,
                                        ResourceRawReadback *readback) {
    Range *r = malloc(sizeof *r);
    if (!r) rt_fatal("vk: out of memory");
    prepare_gpu_write(r, addr, size, span, readback, 1, 0);
    return r;
}

static Range *begin_gpu_write(uint64_t addr, uint64_t size, const VkMemSpan *span) {
    return begin_gpu_write_qualified(addr, size, span, NULL);
}

static void end_gpu_write(VkExec *ex, Range *r) {
    resource_effects_buffers_commit();
    vk_usnap_drop(r->addr, r->size);
    if (!r->gpu_only) vk_mem_gpu_pending(r->addr, r->size);
    r->fence = ex->fence;
    vk_completion_add_owned(ex->fence, guest_written_cb, guest_written_cancel, r);
}

// Counter data and event words span at most two guest pages. Take normalized claims only with all their
// original intervals and the actual recorded host mapping. The conservative canonical guard otherwise remains.
typedef struct {
    uint64_t address, bytes, fence, mapping;
    RcRegistryWrite raw, mapped[2];
    uint32_t count;
} CpuResultTarget;

int mem_cpu_result_write_hold(uint64_t address, uint64_t size, uint64_t mapping, int early);
void mem_cpu_result_write_unlock_protection(int early);

static CpuResultTarget result_target(uint64_t address, uint64_t bytes, uint64_t fence) {
    CpuResultTarget target = {.address = address, .bytes = bytes, .fence = fence, .mapping = mem_mapping_serial()};
    RcInterval intervals[2];
    uint32_t count = 0;
    if (mem_backing_project(address, bytes, intervals, 2, &count) == RC_BACKING_OK && count &&
        mem_mapping_range_unchanged(address, bytes, target.mapping) &&
        resource_effects_buffer_result_take(address, bytes, intervals, count, &target.raw, target.mapped))
        target.count = count;
    else if (!resource_effects_buffer_result_take(address, bytes, NULL, 0, &target.raw, NULL)) {
        resource_effects_buffer_prepare(address, bytes, 1);
        resource_effects_buffers_commit();
    }
    return target;
}

static uint32_t result_writers(const CpuResultTarget *target) { return (target->raw.id != 0) + target->count; }

static void result_ticket_dispose(RcRegistryWrite ticket, uint64_t fence, int written) {
    if (!ticket.id) return;
    RcRegistry *registry = rc_registry_runtime();
    if (!written) rc_registry_write_cancel(registry, ticket);
    else if (rc_registry_write_submit(registry, ticket, fence) != RC_REGISTRY_OK ||
             rc_registry_write_complete(registry, ticket, 1) != RC_REGISTRY_OK)
        rc_registry_write_abandon(registry, ticket, 1);
}

static void result_target_dispose(CpuResultTarget *target, int written, int early) {
    if (written) {
        mem_cpu_result_write_unlock_protection(early);
        vk_guest_written(target->address, target->bytes);
    }
    for (uint32_t i = 0; i < target->count; ++i)
        result_ticket_dispose(target->mapped[i], target->fence, written);
    result_ticket_dispose(target->raw, target->fence, written);
    if (written) mem_read_release();
}

typedef struct {
    CpuResultTarget target;
    volatile uint32_t *val;
    uint32_t mode, value;
} EventWrite;

// The side effects below that ran after a waiter on the executed timeline had gone on (vk_sync.c vk_sync_effect_late):
// the game was already past the wait after its submit when these reached its memory.
static volatile uint64_t late_events, late_counters, late_counts;

void vk_exec_late_stats(uint64_t *events, uint64_t *counters, uint64_t *counts) {
    *events = __atomic_exchange_n(&late_events, 0, __ATOMIC_RELAXED);
    *counters = __atomic_exchange_n(&late_counters, 0, __ATOMIC_RELAXED);
    *counts = __atomic_exchange_n(&late_counts, 0, __ATOMIC_RELAXED);
}

static int event_result(void *arg, int early) {
    EventWrite *e = arg;
    CpuResultTarget *target = &e->target;
    const int held = mem_cpu_result_write_hold(target->address, target->bytes, target->mapping, early);
    if (!held) return 0;
    if (held > 0) {
        if (vk_sync_effect_late()) __atomic_fetch_add(&late_events, 1, __ATOMIC_RELAXED);
        if (e->mode == NVN_EVENT_SIGNAL_MODE_ADD) __atomic_fetch_add(e->val, e->value, __ATOMIC_RELEASE);
        else __atomic_store_n(e->val, e->value, __ATOMIC_RELEASE);
    }
    result_target_dispose(target, held > 0, early);
    free(e);
    return 1;
}

static void event_cb(void *arg) { (void)event_result(arg, 0); }
static int event_prefix(void *arg) { return event_result(arg, 1); }

static void event_cancel(void *arg, int may_have_executed) {
    (void)may_have_executed; // Only the host callback writes this event word.
    EventWrite *e = arg;
    result_target_dispose(&e->target, 0, 0);
    free(e);
}

// NVNcounterData = {counter, timestamp}; timestamps are Tegra 19.2 MHz ticks (the base of GetSystemTick).
static void write_counter(uint64_t addr, uint64_t counter) {
    uint64_t rec[2] = {counter, (uint64_t)((unsigned __int128)kern_now_ns() * 12 / 625)};
    memcpy((void *)(uintptr_t)addr, rec, sizeof rec);
}

// Reports other than samples passed (timestamps; the statistics counters are not modelled) write a counter of 0. The
// counter word matters: Ocarina writes {1, 0} into a record from the CPU, reports TIMESTAMP_TOP into it and gates
// clears on it differing from a zero record (mode 1), clears that must not run.
static void pending_finished(uint64_t addr, uint64_t seq, int wrote);

typedef struct { CpuResultTarget target; uint64_t seq; } CounterWrite;

static int counter_result(void *arg, int early) {
    CounterWrite *counter = arg;
    CpuResultTarget *target = &counter->target;
    const int held = mem_cpu_result_write_hold(target->address, target->bytes, target->mapping, early);
    if (!held) return 0;
    if (held > 0) {
        if (vk_sync_effect_late()) __atomic_fetch_add(&late_counters, 1, __ATOMIC_RELAXED);
        write_counter(target->address, 0);
    }
    pending_finished(target->address, counter->seq, held > 0);
    result_target_dispose(target, held > 0, early);
    free(counter);
    return 1;
}

static void counter_cb(void *arg) { (void)counter_result(arg, 0); }
static int counter_prefix(void *arg) { return counter_result(arg, 1); }

static void counter_cancel(void *arg, int may_have_executed) {
    (void)may_have_executed; // No GPU command writes this result address.
    CounterWrite *counter = arg;
    pending_finished(counter->target.address, counter->seq, 0);
    result_target_dispose(&counter->target, 0, 0);
    free(counter);
}

// Reports queued by the replay that the GPU has not finished. The condition of RENDER_COND reads a timestamp one as 0
// and a samples-passed one as unknown.
// The newest report per address, in a table probed over PENDING_PROBE slots from the address's hash: Ocarina issues
// hundreds of occlusion reports a frame and conditions draws on them in the same frame, so a ring of the last 256
// reports had dropped the report a condition referred to, which then read an older query's count (often 0) and culled
// visible ground and trees. It also rotates through tens of thousands of record addresses, so an entry whose value is
// in memory (written >= seq: a condition reads memory anyway) gives its slot to a new address; a table that only grew
// filled up after a minute and conditions on the newer records read the CPU's 1 again.
#define PENDING (1u << 16)
#define PENDING_PROBE 32
// seq: the newest report to addr; written: the newest whose value the completion thread has put in guest memory. A
// report counts as pending until then, not until its fence passes: the callback runs after the fence, and in between
// the record still held what the CPU wrote (Ocarina re-arms its condition records with 1 for the next frame), so a
// condition read 1 where the GPU had written 0, a depth clear ran after the depth copy and frames showed only sky.
// frame: the present count (vk_exec_cond_frame_end, in replay order) when the report was replayed. The game arms its
// condition records from the CPU between frames, so within a frame a timestamp report decides the record's value even
// after it reached memory: Ocarina's CPU, running a frame ahead, had re-armed a record with 1 by the time a later depth
// clear of the frame read it, the clear ran after the depth copy and the frame showed only sky (white flashes).
typedef struct { uint64_t addr, seq, frame, mapping; volatile uint64_t written, canceled; int unknown, type; } Pending;
static Pending pending[PENDING];
static uint64_t report_seq;
static uint64_t cond_frame;

// Per-frame counts of conditional work (NX2NAVI_LOG_RCOND=1, vk_exec_cond_frame_end logs them): clears and
// draws issued under a render condition, run or skipped.
unsigned vk_cond_clears_run, vk_cond_clears_skip, vk_cond_draws_skip, vk_cond_depth_run;

void vk_exec_cond_frame_end(uint64_t frame) {
    static int on = -1;
    if (on < 0) on = rt_knob("LOG_RCOND", "0");
    if (on && (vk_cond_clears_run || vk_cond_clears_skip || vk_cond_draws_skip))
        rt_log("vk: frame %llu conditions: clears run %u skipped %u, draws skipped %u, depth clears run %u",
               (unsigned long long)frame, vk_cond_clears_run, vk_cond_clears_skip, vk_cond_draws_skip, vk_cond_depth_run);
    vk_cond_clears_run = vk_cond_clears_skip = vk_cond_draws_skip = vk_cond_depth_run = 0;
    if (on == 2) rt_log("SEQ present %llu", (unsigned long long)frame);
    cond_frame++;
}

static Pending *pending_slot(uint64_t addr, int insert);

static void pending_advance(volatile uint64_t *watermark, uint64_t sequence) {
    uint64_t old = __atomic_load_n(watermark, __ATOMIC_RELAXED);
    while (old < sequence && !__atomic_compare_exchange_n(watermark, &old, sequence, 0,
           __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
}

static void pending_finished(uint64_t addr, uint64_t sequence, int wrote) {
    Pending *e = pending_slot(addr, 0);
    if (!e) return;
    if (!wrote) pending_advance(&e->canceled, sequence);
    pending_advance(&e->written, sequence);
}

// Lookups run on the replay thread and the completion thread; only the replay thread inserts.
static Pending *pending_slot(uint64_t addr, int insert) {
    if (!addr) return NULL;
    uint32_t i = (uint32_t)((addr * 0x9E3779B97F4A7C15ull) >> 48) & (PENDING - 1);
    Pending *free_ = NULL, *victim = NULL;
    for (unsigned n = 0; n < PENDING_PROBE; n++, i = (i + 1) & (PENDING - 1)) {
        Pending *e = &pending[i];
        uint64_t a = __atomic_load_n(&e->addr, __ATOMIC_ACQUIRE);
        if (a == addr) return e;
        if (!insert) continue;
        if (!a) { if (!free_) free_ = e; continue; }
        if (__atomic_load_n(&e->written, __ATOMIC_ACQUIRE) >= e->seq && e->frame != cond_frame && (!victim || e->seq < victim->seq))
            victim = e;   // done, and not from this frame (whose reports still decide their records)
    }
    Pending *e = free_ ? free_ : victim;
    if (!e) return NULL;   // every probed entry still has a report in flight
    e->seq = 0, e->frame = 0, e->unknown = 0, e->type = -1;
    __atomic_store_n(&e->canceled, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&e->written, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&e->addr, addr, __ATOMIC_RELEASE);
    return e;
}

// ---- occlusion counts (samples passed)
//
// After a SAMPLES_PASSED reset, the first draw of a pass begins an occlusion query (precise when the device has
// occlusionQueryPrecise); the query ends with the pass, or at the next report or reset of the counter, and the next
// draw begins another. A Vulkan query begun inside a render pass must end inside it. NX2NAVI always resets, draws the
// tested proxies, reports, so counting stops at a report and restarts at the next reset: queries cover only the draws
// between the two, not every pass of the frame. Once the game reports twice without a reset in between, counting stays
// on for good (cumulative NVN semantics; that one report misses the draws since the previous one). The queries closed since the last
// report or reset form a segment, handed to the completion thread with that report or reset: in submit order it sums
// the segment's results into the running count (a reset drops the sum and zeroes the count) and writes the count of a
// report into guest memory. Slots come from one ring; the completion thread reads and host-resets them
// (hostQueryReset, Vulkan 1.2), so the replay records no reset commands. A full ring (no slot read back yet) leaves the
// draw uncounted and the segment's count at least 1, as does a query still unavailable after its fence. Without hostQueryReset the counts stay 0.
// The ring holds about four frames of Hyrule Field's queries (about 3,500 a frame): the replay workers' chunks take
// blocks of slots sized to their draws (vk_exec_xfer_slots), more than they use, and with 4096 the ring came round to
// slots the completion thread had not reset yet, leaving draws uncounted.
#define OQ_N 16384
#define LOG_ONCE(...) do { static volatile char once_; if (!__atomic_exchange_n(&once_, 1, __ATOMIC_RELAXED)) rt_log(__VA_ARGS__); } while (0)
static VkQueryPool oq_pool;
static int oq_state;                     // 0 not set up, 1 counting available, -1 unavailable
static VkQueryControlFlags oq_flags;
static volatile uint8_t oq_busy[OQ_N];   // from begin until the completion thread read and reset the slot
static uint32_t oq_next;                 // replay: next ring slot
static int oq_counting;                  // replay: draws are counted (a reset since the last report, or oq_keep)
static int oq_reported;                  // replay: a samples-passed report since the last reset
static int oq_keep;                      // replay: the game reported twice without a reset: count every draw
static int oq_open = -1;                 // replay: the slot whose query is active in the open pass
static uint32_t *oq_seg;                 // replay: slots closed since the last report or reset
static uint32_t oq_nseg, oq_capseg;
static int oq_lost;                      // replay: the segment missed a draw (ring full)
static uint64_t oq_count;                // completion thread: samples since the last reset

typedef struct {
    uint64_t addr, seq;
    CpuResultTarget target;
    uint64_t result_value;
    int reset, resolved;
    volatile int32_t lost;
    uint32_t n, cap, first;
    uint32_t *q;
    void *release_block;
} OqSegment;

// The submitting thread allocates these in stream order. The result queue calls them in the
// same order, so the last callback in a full block can release the storage for the whole block.
enum { OQ_SEGMENTS_PER_BLOCK = 128 };
static OqSegment *oq_block;
static unsigned oq_used;

static OqSegment *oq_new_segment(void) {
    if (!oq_block) {
        oq_block = calloc(OQ_SEGMENTS_PER_BLOCK, sizeof *oq_block);
        if (!oq_block) rt_fatal("vk: out of memory (occlusion reports)");
    }
    OqSegment *s = &oq_block[oq_used++];
    s->q = &s->first;
    s->cap = 1;
    if (oq_used == OQ_SEGMENTS_PER_BLOCK) {
        s->release_block = oq_block;
        oq_block = NULL;
        oq_used = 0;
    }
    return s;
}

static void oq_reserve_slots(OqSegment *s, uint32_t cap) {
    if (cap <= s->cap) return;
    if (s->q == &s->first) {
        s->q = malloc(sizeof *s->q * cap);
        if (s->q && s->n) s->q[0] = s->first;
    } else {
        s->q = realloc(s->q, sizeof *s->q * cap);
    }
    if (!s->q) rt_fatal("vk: out of memory (occlusion slots)");
    s->cap = cap;
}

// The replay workers (vk_exec.c "parallel groups") record the draws of one group at once. The front pass replays a
// group's samples-passed resets and reports in the order of the stream before the workers record (vk_exec_xfer_front):
// each makes its segment, queued for the completion thread in that order, and they are listed in GS. A worker follows
// the counting as the stream does from its chunk's first op (vk_exec_xfer_chunk_state): XW.counting and the segment its
// closed queries belong to, the next one at or after its position in the stream (XW.seg; past the group's last, the
// pending list oq_seg, which a later reset or report takes). It keeps the query open in its own pass (XW.open), takes
// ring slots from its chunk's block and keeps the slots it closes with their segment in its chunk's list (CP), which
// vk_exec_xfer_group_merge puts into the segments once the group is done, chunk after chunk: under a lock per slot, the
// workers waited for each other at every query. XW.cond: the decisions of its chunk's render conditions, made by the
// front pass in the order of the stream.
// The blocks (vk_exec_xfer_slots): the front pass gives each chunk as many slots as it has draws that count samples and
// render, one after the other, so the slots follow the stream as the replay's own do and the completion thread reads
// and resets them in long runs (oq_take). Taken from the ring at once, the slots of a group's chunks interleaved: four
// times the result calls and a reset per slot, 3.5 ms more of the wait after a frame's first submission (RX 7900 XT,
// Hyrule Field, 3 workers). A chunk that needs more than its block takes them from the ring.
static _Thread_local struct {
    int on, open, counting, reported, keep, chunk, g;
    uint32_t seg, qnext, qend;
    const uint8_t *cond;
    uint32_t ncond, i;
} XW = {.open = -1};
// GS: per group slot (vk_exec.c LIVE_GROUPS), the front pass's segments of the group. tail: with NX2NAVI_REPLAY_PIPE
// the submitting thread replays on past the group before its chunks are done: the first segment made after the
// group's front pass (tail_wait), by the next group's front pass or the replay, takes the queries the chunks close
// after the group's last report or reset, which in the stream come before that one's own.
#define GS_GROUPS 4
static struct { int tail_wait; OqSegment **s, *tail; uint32_t n, cap; } GS[GS_GROUPS];
static int gs_on = -1;                   // the group slot whose front pass runs
#define CP_CHUNKS 32
static struct { uint32_t *seg, *q, n, cap; } CP[GS_GROUPS][CP_CHUNKS];   // per chunk: closed slots and their segment

void vk_exec_xfer_group(int group) {   // a group's front pass begins (its slot), or it ended (-1): the list stays
    if (group >= GS_GROUPS) rt_fatal("vk: parallel group slot %d of %d", group, GS_GROUPS);
    if (group >= 0) GS[group].n = 0, GS[group].tail_wait = 0, GS[group].tail = NULL;
    else if (gs_on >= 0) GS[gs_on].tail_wait = 1;   // until vk_exec_xfer_group_merge
    gs_on = group;
}

int vk_exec_xfer_counting(void) { return oq_counting; }

uint32_t vk_exec_xfer_slots(uint32_t n) {   // the workers of a group the submitting thread went on past take some too
    return __atomic_fetch_add(&oq_next, n, __ATOMIC_RELAXED);
}

uint64_t vk_exec_xfer_chunk_state(void) {
    return (uint64_t)GS[gs_on].n << 8 | (uint64_t)(oq_counting & 1) | (uint64_t)(oq_reported & 1) << 1 | (uint64_t)(oq_keep & 1) << 2;
}

void vk_exec_xfer_worker(int on, const uint8_t *cond, uint32_t ncond, uint64_t state, uint32_t slot0, uint32_t nslots,
                         int chunk, int group) {
    if (chunk < 0 || chunk >= CP_CHUNKS) rt_fatal("vk: replay worker chunk %d of at most %d", chunk, CP_CHUNKS);
    if (group < 0 || group >= GS_GROUPS) rt_fatal("vk: parallel group slot %d of %d", group, GS_GROUPS);
    XW.on = on, XW.open = -1, XW.cond = cond, XW.ncond = ncond, XW.i = 0, XW.chunk = chunk, XW.g = group;
    XW.qnext = slot0, XW.qend = slot0 + nslots;
    XW.counting = (int)(state & 1), XW.reported = (int)(state >> 1 & 1), XW.keep = (int)(state >> 2 & 1);
    XW.seg = (uint32_t)(state >> 8);
}

// Adds closed slot q to the segment a worker's queries belong to now, or the pending list.
static void seg_add(uint32_t q) {
    __typeof__(CP[0][0]) *l = &CP[XW.g][XW.chunk];
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 256;
        if (!(l->seg = realloc(l->seg, sizeof *l->seg * l->cap)) || !(l->q = realloc(l->q, sizeof *l->q * l->cap)))
            rt_fatal("vk: out of memory");
    }
    l->seg[l->n] = XW.seg, l->q[l->n++] = q;
}

void vk_exec_xfer_group_merge(int group, int nchunks) {
    __typeof__(GS[0]) *gs = &GS[group];
    for (int c = 0; c < nchunks && c < CP_CHUNKS; c++) {
        __typeof__(CP[0][0]) *l = &CP[group][c];
        for (uint32_t i = 0; i < l->n; i++) {
            uint32_t q = l->q[i];
            OqSegment *s = l->seg[i] < gs->n ? gs->s[l->seg[i]] : gs->tail;
            if (s) {
                if (s->n == s->cap) oq_reserve_slots(s, s->cap * 2);
                s->q[s->n++] = q;
            } else {
                if (oq_nseg == oq_capseg) {
                    oq_capseg = oq_capseg ? oq_capseg * 2 : 64;
                    if (!(oq_seg = realloc(oq_seg, sizeof *oq_seg * oq_capseg))) rt_fatal("vk: out of memory");
                }
                oq_seg[oq_nseg++] = q;
            }
        }
        l->n = 0;
    }
    gs->tail_wait = 0, gs->tail = NULL;
}

static int oq_ready(void) {
    if (oq_state) return oq_state > 0;
    VkCtx *v = vk_ctx();
    // vk_device.c enables every feature the device reports, so supported means enabled.
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceFeatures2(v->phys, &f2);
    oq_state = -1;
    if (!f12.hostQueryReset) {
        rt_log("vk: no hostQueryReset: samples-passed counters report 0");
        return 0;
    }
    VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION,
                                .queryCount = OQ_N};
    VkResult r = vkCreateQueryPool(v->device, &qi, NULL, &oq_pool);
    if (r != VK_SUCCESS) {
        rt_log("vk: occlusion query pool creation failed (%d): samples-passed counters report 0", (int)r);
        return 0;
    }
    vkResetQueryPool(v->device, oq_pool, 0, OQ_N);
    oq_flags = f2.features.occlusionQueryPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0;
    oq_state = 1;
    return 1;
}

static void oq_close(VkExec *ex) {
    int *open = XW.on ? &XW.open : &oq_open;
    if (*open < 0) return;
    vkCmdEndQuery(ex->cb, oq_pool, (uint32_t)*open);
    ex->recorded++;
    if (XW.on) seg_add((uint32_t)*open);
    else {
        if (oq_nseg == oq_capseg) {
            oq_capseg = oq_capseg ? oq_capseg * 2 : 64;
            oq_seg = realloc(oq_seg, sizeof *oq_seg * oq_capseg);
            if (!oq_seg) rt_fatal("vk: out of memory");
        }
        oq_seg[oq_nseg++] = (uint32_t)*open;
    }
    *open = -1;
}

void vk_exec_oq_draw(VkExec *ex) {
    int *open = XW.on ? &XW.open : &oq_open;
    if (!(XW.on ? XW.counting : oq_counting) || *open >= 0) return;
    // a worker takes the next slot of its chunk's block, past it one from the ring at once (as the replay does, while
    // a group's workers may still take some); a busy one is lost, not tried again
    uint32_t q = (XW.on && XW.qnext != XW.qend ? XW.qnext++ : __atomic_fetch_add(&oq_next, 1, __ATOMIC_RELAXED)) % OQ_N;
    if (__atomic_load_n(&oq_busy[q], __ATOMIC_ACQUIRE)) {
        warn_once(W_QUERY, "occlusion query ring full: draws left uncounted");
        if (XW.on && XW.seg < GS[XW.g].n) __atomic_store_n(&GS[XW.g].s[XW.seg]->lost, 1, __ATOMIC_RELAXED);
        else __atomic_store_n(&oq_lost, 1, __ATOMIC_RELAXED);
        return;
    }
    __atomic_store_n(&oq_busy[q], 1, __ATOMIC_RELAXED);
    vkCmdBeginQuery(ex->cb, oq_pool, q, oq_flags);
    ex->recorded++;
    *open = (int)q;
}

void vk_exec_oq_pass_end(VkExec *ex) { oq_close(ex); }

static void oq_batch_drop(void);   // the results kept by the completion thread (oq_take)

void vk_exec_xfer_shutdown(void) {
    free(oq_block);
    oq_block = NULL;
    oq_used = 0;
    if (oq_state > 0) vkDestroyQueryPool(vk_ctx()->device, oq_pool, NULL);
    oq_pool = VK_NULL_HANDLE, oq_state = 0, oq_next = 0, oq_counting = oq_reported = oq_keep = 0, oq_open = -1;
    oq_nseg = 0, oq_lost = 0, oq_count = 0;
    memset((void *)oq_busy, 0, sizeof oq_busy);
    oq_batch_drop();
}

// The completion thread reads the results in batches (NX2NAVI_OQ_BATCH, default 1; 0: every segment by itself, as
// before). The game tests one proxy per report, so a segment holds one query, and a frame of Hyrule Field has about a
// hundred of them: one vkGetQueryPoolResults and one vkResetQueryPool each. On an RX 7900 XT (26.10.1) each of those
// calls goes into the kernel, and the two hundred took 3.9 ms of every frame on the completion thread, which runs a
// submission's callbacks before it lets the submission's waiters go: the game's main thread waits for the previous
// frame's fence before it lets the next frame's GPU work start, so the frame after one replayed inside its submit
// call began 4 to 6 ms late with every thread idle. Slots come from the ring in order, so the slots of the segments
// that follow lie behind the one asked for: one call reads OQ_BATCH slots from there on with their availability, the
// available ones are kept (the results stay in the pool until the reset), and the segments after it take theirs from
// what is kept. A slot not available in the batch (its part had not run yet) is read again when its segment comes.
// The slots taken are reset in runs, one vkResetQueryPool for each: a run ends when a slot that does not continue it
// is taken or a new batch is read. Until then its slots stay busy for the replay, at most OQ_BATCH of the ring's
// OQ_N, also while the game reports nothing.
#define OQ_BATCH 256
static struct {
    uint32_t first, n;               // the slots kept: [first, first + n)
    uint64_t v[OQ_BATCH * 2];        // per slot: samples, available
    uint8_t taken[OQ_BATCH];
    uint32_t r0, rn;                 // the run of taken slots still to be reset
    uint64_t calls, slots, segs;     // since the last perf line: result calls, slots they read, segments served
} OQB;
static int oq_batch_mode = -1;
static int oq_reset_probe_mode;
static struct {
    uint64_t window, discarded_segments, discarded_slots, result_segments, result_slots, result_calls, reset_calls;
} oq_reset_probe;

static void oq_reset_probe_segment(const OqSegment *s) {
    if (!oq_reset_probe_mode) oq_reset_probe_mode = rt_knob("OQ_RESET_TRACE", "0") ? 1 : -1;
    if (oq_reset_probe_mode < 0) return;
    if (s->reset) {
        oq_reset_probe.discarded_segments += s->n != 0;
        oq_reset_probe.discarded_slots += s->n;
    } else {
        oq_reset_probe.result_segments += s->n != 0;
        oq_reset_probe.result_slots += s->n;
    }
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame / 60 == oq_reset_probe.window) return;
    oq_reset_probe.window = frame / 60;
    rt_log("occlusion reset work: frame=%llu discarded_segments=%llu discarded_slots=%llu "
           "result_segments=%llu result_slots=%llu result_calls=%llu reset_calls=%llu",
           (unsigned long long)frame, (unsigned long long)oq_reset_probe.discarded_segments,
           (unsigned long long)oq_reset_probe.discarded_slots, (unsigned long long)oq_reset_probe.result_segments,
           (unsigned long long)oq_reset_probe.result_slots, (unsigned long long)oq_reset_probe.result_calls,
           (unsigned long long)oq_reset_probe.reset_calls);
}

static void oq_batch_drop(void) { OQB.n = OQB.rn = 0; }

static void oq_reset_flush(VkDevice dev) {
    if (!OQB.rn) return;
    vkResetQueryPool(dev, oq_pool, OQB.r0, OQB.rn);
    if (oq_reset_probe_mode > 0) ++oq_reset_probe.reset_calls;
    for (uint32_t k = 0; k < OQB.rn; k++) __atomic_store_n(&oq_busy[OQB.r0 + k], 0, __ATOMIC_RELEASE);
    OQB.rn = 0;
}

static void oq_read(VkDevice dev, uint32_t first, uint32_t n) {
    VkResult r = vkGetQueryPoolResults(dev, oq_pool, first, n, sizeof OQB.v[0] * 2 * n, OQB.v, 2 * sizeof OQB.v[0],
                                       VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if (r != VK_SUCCESS && r != VK_NOT_READY) {
        vk_device_lost_check(r, "the read of occlusion query results");
        rt_fatal("vk: occlusion query results failed (%d)", (int)r);
    }
    OQB.first = first, OQB.n = n;
    memset(OQB.taken, 0, n);
    OQB.calls++, OQB.slots += n;
    if (oq_reset_probe_mode > 0) ++oq_reset_probe.result_calls;
}

static void oq_recycle_slot(VkDevice dev, uint32_t q) {
    const uint32_t k = q - OQB.first;
    // Invalidate the old cached value before the ring can hand this slot to a later recording.
    if (q >= OQB.first && k < OQB.n) OQB.taken[k] = 1;
    if (OQB.rn && (q != OQB.r0 + OQB.rn || OQB.rn == OQ_BATCH)) oq_reset_flush(dev);
    if (!OQB.rn) OQB.r0 = q;
    OQB.rn++;
}

// The samples of slot q, whose submission has completed; *avail 0 when the query has no result.
static uint64_t oq_take(VkDevice dev, uint32_t q, int *avail) {
    uint32_t k = q - OQB.first;
    if (!(q >= OQB.first && k < OQB.n && !OQB.taken[k] && OQB.v[2 * k + 1])) {
        // not kept, or kept as unavailable (read before its part ran): from this slot on, up to the replay's next slot
        oq_reset_flush(dev);   // before the kept results go: the run's slots are among them
        uint32_t next = __atomic_load_n(&oq_next, __ATOMIC_RELAXED) % OQ_N, n = OQ_N - q;
        if (next > q && next - q < n) n = next - q;
        if (n > OQ_BATCH) n = OQ_BATCH;
        if (oq_batch_mode == 0) n = 1;
        oq_read(dev, q, n);
        k = 0;
    }
    oq_recycle_slot(dev, q);
    *avail = OQB.v[2 * k + 1] != 0;
    return OQB.v[2 * k];
}

static void oq_resolve(OqSegment *s) {
    if (s->resolved) return;
    s->resolved = 1;
    oq_reset_probe_segment(s);
    VkDevice dev = vk_ctx()->device;
    if (oq_batch_mode < 0) oq_batch_mode = cfg_bool("NX2NAVI_OQ_BATCH");
    // a segment the replay workers filled lists its slots in the order the chunks closed them: in ring order, they are
    // taken in runs (oq_take)
    for (uint32_t i = 1; i < s->n; i++) {
        uint32_t v = s->q[i], j = i;
        for (; j && s->q[j - 1] > v; j--) s->q[j] = s->q[j - 1];
        s->q[j] = v;
    }
    if (s->reset) {
        // This completed segment ends at a reset. None of its numeric values can reach a report.
        for (uint32_t i = 0; i < s->n; ++i) oq_recycle_slot(dev, s->q[i]);
        oq_count = 0;
        return;
    }
    uint64_t sum = 0;
    for (uint32_t i = 0; i < s->n; i++) {
        // The fence has passed, so a query that is still unavailable will not become available: waiting would block the
        // completion thread, and with it every later callback, for good. It counts as visible (one sample).
        int avail;
        uint64_t v = oq_take(dev, s->q[i], &avail);
        if (avail) sum += v;
        else {
            sum += 1;
            vk_device_lost_poll();   // a query its submission never wrote: on a lost device the run ends here
            LOG_ONCE("vk: occlusion query slot %u not available after its fence, counted as visible", s->q[i]);
        }
    }
    if (s->n && ++OQB.segs >= 12000) {
        if (rt_trace & RT_TRACE_PERF)
            rt_log("perf: occlusion queries: %llu segments read with %llu result calls of %.1f slots on average",
                   (unsigned long long)OQB.segs, (unsigned long long)OQB.calls,
                   OQB.calls ? (double)OQB.slots / (double)OQB.calls : 0.0);
        OQB.calls = OQB.slots = OQB.segs = 0;
    }
    oq_count += sum;
    if (s->lost && !oq_count) oq_count = 1;
    s->result_value = oq_count;
}

static void oq_dispose(OqSegment *s) {
    if (s->q != &s->first) free(s->q);
    if (s->release_block) free(s->release_block);
}

static int oq_result(void *arg, int early) {
    OqSegment *s = arg;
    // A completed query is immutable. Keep its numeric result if host access needs normal completion.
    oq_resolve(s);
    if (s->addr) {
        CpuResultTarget *target = &s->target;
        const int held = mem_cpu_result_write_hold(target->address, target->bytes, target->mapping, early);
        if (!held) return 0;
        if (held > 0) {
            if (vk_sync_effect_late()) __atomic_fetch_add(&late_counts, 1, __ATOMIC_RELAXED);
            write_counter(s->addr, s->result_value);
        }
        pending_finished(s->addr, s->seq, held > 0);
        result_target_dispose(target, held > 0, early);
    }
    oq_dispose(s);
    return 1;
}

static void oq_cb(void *arg) { (void)oq_result(arg, 0); }
static int oq_prefix(void *arg) { return oq_result(arg, 1); }

static void oq_cancel(void *arg, int may_have_executed) {
    (void)may_have_executed;
    OqSegment *s = arg;
    // A report may own samples from earlier handed parts. Its cancellation alone never frees those query slots.
    if (s->addr) {
        pending_finished(s->addr, s->seq, 0);
        result_target_dispose(&s->target, 0, 0);
    }
    oq_dispose(s);
}

// Hands the segment to the completion thread with a report (addr; 0: no CPU-visible memory) or a reset.
static void oq_segment(VkExec *ex, uint64_t addr, int reset) {
    oq_close(ex);
    OqSegment *s = oq_new_segment();
    oq_reserve_slots(s, oq_nseg);
    s->addr = addr, s->seq = report_seq, s->reset = reset, s->lost = oq_lost, s->n = oq_nseg;
    if (addr) s->target = result_target(addr, sizeof(NVNcounterData), ex->fence);
    if (oq_nseg) memcpy(s->q, oq_seg, sizeof *s->q * oq_nseg);
    if (gs_on >= 0) {   // the front pass: the workers add the queries of the group's ops before it
        __typeof__(GS[0]) *gs = &GS[gs_on];
        if (gs->n == gs->cap) {
            gs->cap = gs->cap ? gs->cap * 2 : 64;
            if (!(gs->s = realloc(gs->s, sizeof *gs->s * gs->cap))) rt_fatal("vk: out of memory");
        }
        gs->s[gs->n++] = s;
    }
    for (int g = 0; g < GS_GROUPS; g++)   // the first made after a group's front pass
        if (GS[g].tail_wait && !GS[g].tail) GS[g].tail = s;
    oq_nseg = 0, oq_lost = 0;
    vk_completion_add_recorded_result(ex->fence, oq_cb, oq_cancel, s, oq_prefix, result_writers(&s->target));
}

static void reset_counter(VkExec *ex, const p_reset_counter *p) {
    if (p->type != NVN_COUNTER_TYPE_SAMPLES_PASSED || !oq_ready()) return;
    oq_segment(ex, 0, 1);
    oq_counting = 1, oq_reported = 0;
}

// A samples-passed report: the segment goes with it (addr 0: no CPU-visible memory) and counting stops until the next
// reset, unless reports came without resets before.
static void oq_report(VkExec *ex, uint64_t addr) {
    oq_segment(ex, addr, 0);
    if (oq_reported && !oq_keep) {
        oq_keep = 1;
        rt_log("vk: samples passed reported twice without a reset: counting every draw from now on");
    }
    oq_reported = 1;
    if (!oq_keep) oq_counting = 0;
}

// ---- event order check
// The game orders work between its queues with events: a command buffer waits (WaitEvent) until another's SignalEvent
// has set the value. Every submission replays here on one queue in the order it came, and a wait records nothing, so a
// wait whose signal comes in a later submission does not hold its work back: that work runs before what it waits for.
// The replay keeps the value each event reaches in replay order (ev_seen, the signals recorded so far, on top of the
// value in memory) and counts the waits it reaches unmet; NX2NAVI_TRACE=perf logs the count, and the first few are
// logged as they happen. Replay thread only.
#define EV_SEEN 64
static struct { volatile uint32_t *val; uint32_t v; } ev_seen[EV_SEEN];
static int ev_n, ev_next;
static uint64_t ev_waits, ev_unmet, ev_late, ev_late_subs;
// Waits reached unmet, until a replayed signal meets them (ev_late: the signal came that many submissions later, so
// the work after the wait ran before the work it waited for) or they are pushed out by newer ones.
#define EV_OPEN 64
static struct { volatile uint32_t *val; uint32_t mode, value; uint64_t sub; } ev_open[EV_OPEN];
static int ev_open_n;

static uint32_t *ev_slot(volatile uint32_t *val, int create) {
    for (int i = 0; i < ev_n; i++)
        if (ev_seen[i].val == val) return &ev_seen[i].v;
    if (!create) return NULL;
    int i = ev_n < EV_SEEN ? ev_n++ : ev_next++ % EV_SEEN;
    ev_seen[i].val = val, ev_seen[i].v = __atomic_load_n(val, __ATOMIC_ACQUIRE);
    return &ev_seen[i].v;
}

static int ev_holds(uint32_t have, uint32_t mode, uint32_t want) {
    return mode == NVN_EVENT_WAIT_MODE_GEQUAL_WRAP ? (int32_t)(have - want) >= 0 : have == want;
}

// ---- events the CPU signals
// Ocarina gates its main queue on the CPU: each frame the game sets one of two events to 0 (they take turns frame by
// frame), submits the worker queues' command buffers and the main queue's, whose first command waits for the event
// to be 1, and signals 1 from the CPU (nvnEventSignal) once it has finished writing what the frame's commands read.
// The signal comes before the main queue's submit call, after it, or while that call is replaying. On the console
// the GPU starts the queue at the signal and reads memory from then on.
// Here a submission's recording begins with the copies of what it reads: the VRAM mirrors' sync and the uniform
// snapshot (vk_exec_record), and the wait is tested when the walk reaches it, some hundred microseconds later. A
// signal that came in between passed the wait, and the frame was drawn from copies taken before the game had
// finished writing: single frames with the scene's shadowing missing or the whole scene black, the interface as it
// was, most of them when other work keeps the CPU busy, since the game's threads then finish later and the signal
// falls into the replay more often.
// So a wait is tested against the value the event had when the submission took its copies: every nvnEventSignal is
// numbered and keeps the value it replaced (vk_exec_event_cpu, before the write), vk_exec_record notes the number at
// its start (vk_exec_event_sync), and a signal with a later number does not count for that submission. The wait then
// stops the submission like any wait reached before its signal, and vk_backend.c submit_sync lets it go on at once
// in a submission of its own, whose copies are taken after the signal.
// NX2NAVI_EVENT_AT_SYNC=0: the value in memory when the walk reaches the wait, as before.
#define CPU_EV 16
#define CPU_EV_HIST 8
static struct { const void *val; uint64_t seq[CPU_EV_HIST]; uint32_t before[CPU_EV_HIST]; unsigned n; } cpu_ev[CPU_EV];
static int cpu_ev_n;                             // cpu_ev_lock
static uint64_t cpu_ev_seq;                      // cpu_ev_lock: nvnEventSignal calls so far
static uint64_t ev_sync_seq = UINT64_MAX;        // cpu_ev_lock: cpu_ev_seq at the recording's start; UINT64_MAX outside one
static PlatMutex cpu_ev_lock = PLAT_MUTEX_INIT;
static uint64_t ev_after_sync;                   // replay: waits only a signal after the copies would have passed

int vk_exec_event_at_sync(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("EVENT_AT_SYNC", "1");
    return on;
}

void vk_exec_event_cpu(const void *event) {
    plat_mutex_lock(&cpu_ev_lock);
    int i = 0;
    while (i < cpu_ev_n && cpu_ev[i].val != event) i++;
    if (i == cpu_ev_n && cpu_ev_n < CPU_EV) cpu_ev[cpu_ev_n++].val = event, cpu_ev[i].n = 0;
    cpu_ev_seq++;
    if (i < cpu_ev_n) {
        unsigned k = cpu_ev[i].n++ % CPU_EV_HIST;
        cpu_ev[i].seq[k] = cpu_ev_seq, cpu_ev[i].before[k] = __atomic_load_n((const volatile uint32_t *)event, __ATOMIC_ACQUIRE);
    }
    plat_mutex_unlock(&cpu_ev_lock);
}

// 1 when the CPU has signalled this event before (nvnEventSignal): its waits are gates the game opens from the CPU.
int vk_exec_event_cpu_known(const void *event) {
    plat_mutex_lock(&cpu_ev_lock);
    int i = 0;
    while (i < cpu_ev_n && cpu_ev[i].val != event) i++;
    int known = i < cpu_ev_n;
    plat_mutex_unlock(&cpu_ev_lock);
    return known;
}

// The wait's condition on the value in memory now, whatever the replay has seen. Any thread.
int vk_exec_event_holds_now(const void *payload) {
    const p_wait_event *p = payload;
    return ev_holds(__atomic_load_n(p->val, __ATOMIC_ACQUIRE), p->mode, p->value);
}

void vk_exec_event_sync(int begin) {
    plat_mutex_lock(&cpu_ev_lock);
    ev_sync_seq = begin ? cpu_ev_seq : UINT64_MAX;
    plat_mutex_unlock(&cpu_ev_lock);
}

uint64_t vk_exec_event_late_take(void) {
    uint64_t n = ev_after_sync;
    ev_after_sync = 0;
    return n;
}

// The event's value in memory, and in *at_sync the value it had when the submission being recorded took its copies
// (the same outside a recording, and for an event the CPU has not signalled since).
static uint32_t ev_mem(volatile uint32_t *val, uint32_t *at_sync) {
    uint32_t mem = __atomic_load_n(val, __ATOMIC_ACQUIRE);
    *at_sync = mem;
    plat_mutex_lock(&cpu_ev_lock);
    if (ev_sync_seq != UINT64_MAX)
        for (int i = 0; i < cpu_ev_n; i++) {
            if (cpu_ev[i].val != (const void *)val) continue;
            uint64_t first = UINT64_MAX;
            unsigned n = cpu_ev[i].n < CPU_EV_HIST ? cpu_ev[i].n : CPU_EV_HIST;
            for (unsigned k = 0; k < n; k++)   // the earliest signal after the copies replaced the value they saw
                if (cpu_ev[i].seq[k] > ev_sync_seq && cpu_ev[i].seq[k] < first) first = cpu_ev[i].seq[k], *at_sync = cpu_ev[i].before[k];
            break;
        }
    plat_mutex_unlock(&cpu_ev_lock);
    return mem;
}

// Whether the wait holds. *late: it holds only by a CPU signal that came after the submission's copies.
static int ev_met(const p_wait_event *p, uint32_t *mem, const uint32_t **seen, int *late) {
    uint32_t at_sync;
    *mem = ev_mem(p->val, &at_sync);
    *seen = ev_slot(p->val, 0);
    int by_seen = *seen && ev_holds(**seen, p->mode, p->value);
    int now = ev_holds(*mem, p->mode, p->value) || by_seen, then = ev_holds(at_sync, p->mode, p->value) || by_seen;
    *late = now && !then;
    return vk_exec_event_at_sync() ? then : now;
}

int vk_exec_event_met(const void *payload) {
    uint32_t mem;
    const uint32_t *seen;
    int late;
    return ev_met(payload, &mem, &seen, &late);
}

int vk_exec_signalled;

int vk_exec_wait_event(const void *payload) {
    const p_wait_event *p = payload;
    ev_waits++;
    uint32_t mem;
    const uint32_t *seen;
    int late;
    int met = ev_met(p, &mem, &seen, &late);
    if (late) {
        ev_after_sync++;
        vk_exec_evt('L', (const void *)p->val, 0);
    }
    if (met) return 1;
    ev_unmet++;
    if (ev_open_n == EV_OPEN) memmove(ev_open, ev_open + 1, sizeof ev_open - sizeof *ev_open), ev_open_n--;
    ev_open[ev_open_n].val = p->val, ev_open[ev_open_n].mode = p->mode, ev_open[ev_open_n].value = p->value;
    ev_open[ev_open_n++].sub = vk_exec_submit_seq;
    static int logged;
    if (logged++ < 8)
        rt_log("vk: event wait reached before its signal: event %p, mode %u, wants %#x, memory %#x, replayed signals %s%#x",
               (void *)p->val, p->mode, p->value, mem, seen ? "" : "none ", seen ? *seen : 0);
    return 0;
}

void vk_exec_event_stats(uint64_t *waits, uint64_t *unmet, uint64_t *late, uint64_t *late_subs) {
    *waits = ev_waits, *unmet = ev_unmet, *late = ev_late, *late_subs = ev_late_subs;
    ev_waits = ev_unmet = ev_late = ev_late_subs = 0;
}

static void signal_event(VkExec *ex, const p_signal_event *p) {
    uint32_t *seen = ev_slot(p->val, 1);
    *seen = p->mode == NVN_EVENT_SIGNAL_MODE_ADD ? *seen + p->value : p->value;
    vk_exec_evt('s', (const void *)p->val, *seen);
    vk_exec_signalled = 1;
    for (int i = 0; i < ev_open_n;)
        if (ev_open[i].val == p->val && ev_holds(*seen, ev_open[i].mode, ev_open[i].value)) {
            ev_late++, ev_late_subs += vk_exec_submit_seq - ev_open[i].sub;
            ev_open[i] = ev_open[--ev_open_n];
        } else i++;
    EventWrite *e = malloc(sizeof *e);
    if (!e) rt_fatal("vk: out of memory");
    *e = (EventWrite){.target = result_target((uintptr_t)p->val, sizeof *p->val, ex->fence),
                      .val = p->val, .mode = p->mode, .value = p->value};
    vk_completion_add_recorded_result(ex->fence, event_cb, event_cancel, e, event_prefix, result_writers(&e->target));
}

static void report_counter(VkExec *ex, const p_report_counter *p) {
    int samples = p->type == NVN_COUNTER_TYPE_SAMPLES_PASSED && oq_ready();
    report_seq++;   // before oq_report / counter_cb take it
    if (nvn_gpu_only(p->addr)) {   // CPU-invisible pool: no host memory behind it
        if (samples) oq_report(ex, 0);
        return;
    }
    VkMemSpan m;
    if (!vk_mem_resolve(p->addr, sizeof(NVNcounterData), &m))
        rt_fatal("vk: counter report at %#llx is in no memory pool", (unsigned long long)p->addr);
    vk_mem_count(m.cls, VK_MUSE_GPU_WRITE, sizeof(NVNcounterData));
    Pending *e = pending_slot(p->addr, 1);
    if (e) e->seq = report_seq, e->frame = cond_frame, e->mapping = mem_mapping_serial(),
           e->unknown = samples, e->type = (int)p->type;
    else LOG_ONCE("vk: a counter report's table neighbourhood is all in flight: conditions on %#llx read memory",
                  (unsigned long long)p->addr);
    if (samples) oq_report(ex, p->addr);
    else {
        CounterWrite *a = malloc(sizeof *a);
        if (!a) rt_fatal("vk: out of memory");
        *a = (CounterWrite){result_target(p->addr, sizeof(NVNcounterData), ex->fence), report_seq};
        vk_completion_add_recorded_result(ex->fence, counter_cb, counter_cancel, a, counter_prefix,
                                          result_writers(&a->target));
    }
}

// ---- conditional rendering

static const Pending *pending_current(uint64_t addr) {
    const Pending *e = pending_slot(addr, 0);
    if (!e || __atomic_load_n(&e->canceled, __ATOMIC_ACQUIRE) >= e->seq ||
        !mem_mapping_range_unchanged(addr, sizeof(NVNcounterData), e->mapping)) return NULL;
    return e;
}

// 1: *v read, 0: not readable, 2: a samples-passed report not in memory yet (unknown)
static int counter_word(uint64_t addr, uint64_t *v) {
    const Pending *e = pending_current(addr);   // the latest report to this mapping decides
    if (e && !e->unknown && e->frame == cond_frame) return *v = 0, 1;   // a timestamp/statistics report of this frame
    if (e && __atomic_load_n(&e->written, __ATOMIC_ACQUIRE) < e->seq) return *v = 0, e->unknown ? 2 : 1;
    VkMemSpan m;
    if (nvn_gpu_only(addr) || !vk_mem_resolve(addr, sizeof *v, &m)) return 0;
    memcpy(v, (const void *)(uintptr_t)addr, sizeof *v);
    vk_mem_count(m.cls, VK_MUSE_CPU_READ, sizeof *v);
    return 1;
}

// The counter type of the newest report to addr the ring still holds, -1 when there is none (NX2NAVI_LOG_RCOND).
static int last_type(uint64_t addr) {
    const Pending *e = pending_current(addr);
    return e ? e->type : -1;
}

// NX2NAVI_LOG_RCOND=ab (diagnosis): the words a condition compares and where each came from: "f" a report replayed
// this frame (0), "p" a pending report (0 or unknown), "m" memory, with the newest report's type and frame.
void vk_exec_cond_why(const p_render_cond *c, char *buf, size_t cap) {
    int o = snprintf(buf, cap, "%#llx mode %d:", (unsigned long long)c->addr, c->mode);
    for (int k = 0; k < 2 && o < (int)cap; k++) {
        uint64_t a = c->addr + 16 * (uint64_t)k;
        const Pending *e = pending_slot(a, 0);
        const char *src = !e ? "m" : !e->unknown && e->frame == cond_frame ? "f"
                        : __atomic_load_n(&e->written, __ATOMIC_ACQUIRE) < e->seq ? "p" : "m";
        o += snprintf(buf + o, cap - (size_t)o, " %llu %s(type %d, frame %lld of %llu)",
                      (unsigned long long)*(const uint64_t *)(uintptr_t)a, src, e ? e->type : -1,
                      e ? (long long)e->frame : -1LL, (unsigned long long)cond_frame);
    }
}

static int cond_enabled(const p_render_cond *c) {
    uint64_t x, y;
    int rx = counter_word(c->addr, &x), ry = counter_word(c->addr + 16, &y);
    if (!rx || !ry) {
        warn_once(W_BUFFER, "conditional render counters at %#llx are not readable: rendering", (unsigned long long)c->addr);
        return 1;
    }
    if (rx == 2 || ry == 2) return 1;   // a samples-passed count not done yet
    int on = c->mode == 0 ? x == y : x != y;
    // NX2NAVI_LOG_RCOND=1: one condition in 499 (up to 300 lines), on or off, with the counter types last reported there
    static int log_on = -1, nlog;
    static unsigned ncond;
    if (log_on < 0) log_on = rt_knob("LOG_RCOND", "0");
    if (log_on && ncond++ % 499 == 0 && nlog < 300) {
        nlog++;
        // (pending: the report value has not reached guest memory yet)
        int px = 0, py = 0;   // the word came from a report not done yet (forced to 0) rather than memory
        const Pending *ex_ = pending_slot(c->addr, 0), *ey_ = pending_slot(c->addr + 16, 0);
        px = ex_ && ex_->written < ex_->seq, py = ey_ && ey_->written < ey_->seq;
        const uint64_t *m = (const uint64_t *)(uintptr_t)c->addr;
        rt_log("vk: render condition %s at %#llx mode %d: %llu (type %d%s) vs %llu (type %d%s); memory %llx %llx %llx %llx",
               on ? "on" : "off", (unsigned long long)c->addr, c->mode, (unsigned long long)x, last_type(c->addr), px ? ", pending" : "",
               (unsigned long long)y, last_type(c->addr + 16), py ? ", pending" : "", (unsigned long long)m[0],
               (unsigned long long)m[1], (unsigned long long)m[2], (unsigned long long)m[3]);
    }
    return on;
}

// ---- textures

typedef struct {
    const VkTexImage *img;
    VkImageAspectFlags aspect;
    uint32_t level, layer0;
    int bpb, bw, bh;
    int32_t x, y, z;           // region origin
    uint32_t w, h, nz;         // region extent; nz: slices (3D) or layers
} Sub;

enum TransferCensusRole { CENSUS_B2B, CENSUS_B2T, CENSUS_T2B, CENSUS_T2T, CENSUS_COPIES };
static const char *const transfer_census_names[] = {"b2b", "b2t", "t2b", "t2t"};
static uint64_t transfer_census_count[CENSUS_COPIES][2];
static uint64_t transfer_census_legs[CENSUS_COPIES][2];

static int transfer_census_enabled(void) {
    static int mode;
    int value = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (!value) {
        value = rt_knob("TRANSFER_CENSUS", "0") ? 2 : 1;
        __atomic_store_n(&mode, value, __ATOMIC_RELAXED);
    }
    return value == 2;
}

void vk_exec_transfer_census_report(void) {
    if (!transfer_census_enabled()) return;
    for (unsigned kind = 0; kind < CENSUS_COPIES; ++kind) {
        for (unsigned world = 0; world < 2; ++world) {
            rt_log("resource-core transfer-census total copy=%s world=%u originals=%llu commands=%llu",
                   transfer_census_names[kind], world,
                   (unsigned long long)__atomic_load_n(&transfer_census_count[kind][world], __ATOMIC_RELAXED),
                   (unsigned long long)__atomic_load_n(&transfer_census_legs[kind][world], __ATOMIC_RELAXED));
        }
    }
}

static void transfer_census(enum TransferCensusRole kind, int first, const char *path,
                            const Sub *src, const Sub *dst, const VkMemSpan *src_buffer,
                            const VkMemSpan *dst_buffer, const VkBufferImageCopy *layout,
                            uint64_t bytes, uint64_t src_address, uint64_t dst_address) {
    if (!transfer_census_enabled()) return;
    const unsigned world = frame_step_world_us() >= 0;
    __atomic_fetch_add(&transfer_census_legs[kind][world], 1, __ATOMIC_RELAXED);
    if (!first || __atomic_fetch_add(&transfer_census_count[kind][world], 1, __ATOMIC_RELAXED) >= 2) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    rt_log("resource-core transfer-census emitted copy=%s world=%u scene=%llu ordinal=%llu path=%s "
           "src_address=%#llx src_class=%d src_alloc=%u src_image=%p src_format=%u src_aspect=%u "
           "src_mip=%u src_layer=%u src_x=%d src_y=%d src_z=%d src_w=%u src_h=%u src_nz=%u "
           "dst_address=%#llx dst_class=%d dst_alloc=%u dst_image=%p dst_format=%u dst_aspect=%u "
           "dst_mip=%u dst_layer=%u dst_x=%d dst_y=%d dst_z=%d dst_w=%u dst_h=%u dst_nz=%u "
           "row_texels=%u image_rows=%u buffer_envelope=%llu src_buffer=%p dst_buffer=%p src_offset=%llu dst_offset=%llu "
           "src_direct_import=%d dst_direct_import=%d src_type=%u dst_type=%u src_samples=%u dst_samples=%u",
           transfer_census_names[kind], world, (unsigned long long)at.scene, (unsigned long long)at.ordinal, path,
           (unsigned long long)src_address, src_buffer ? src_buffer->cls : 0, src_buffer && src_buffer->alloc,
           src ? (void *)src->img->image : NULL, src ? src->img->format : 0, src ? src->aspect : 0,
           src ? src->level : 0, src ? src->layer0 : 0, src ? src->x : 0, src ? src->y : 0, src ? src->z : 0,
           src ? src->w : 0, src ? src->h : 0, src ? src->nz : 0,
           (unsigned long long)dst_address, dst_buffer ? dst_buffer->cls : 0, dst_buffer && dst_buffer->alloc,
           dst ? (void *)dst->img->image : NULL, dst ? dst->img->format : 0, dst ? dst->aspect : 0,
           dst ? dst->level : 0, dst ? dst->layer0 : 0, dst ? dst->x : 0, dst ? dst->y : 0, dst ? dst->z : 0,
           dst ? dst->w : 0, dst ? dst->h : 0, dst ? dst->nz : 0,
           layout ? layout->bufferRowLength : 0, layout ? layout->bufferImageHeight : 0, (unsigned long long)bytes,
           src_buffer ? (void *)src_buffer->buffer : NULL, dst_buffer ? (void *)dst_buffer->buffer : NULL,
           (unsigned long long)(src_buffer ? src_buffer->offset : 0),
           (unsigned long long)(dst_buffer ? dst_buffer->offset : 0),
           src_buffer && vk_mem_cpu_visible_span(src_buffer, src_address, bytes),
           dst_buffer && vk_mem_cpu_visible_span(dst_buffer, dst_address, bytes),
           src ? (unsigned)src->img->type : 0, dst ? (unsigned)dst->img->type : 0,
           src ? src->img->samples : 0, dst ? dst->img->samples : 0);
}

// Resolves tex, its view and a copy region to image coordinates. 0 (warned) when the copy cannot be replayed.
static int sub_resolve(const tex_t *t, const view_t *v, int has_v, const NVNcopyRegion *r, int defaults_to_level,
                       int write, Sub *s) {
    memset(s, 0, sizeof *s);
    if (!t) return 0;
    TexVkFormat f;
    if (!tex_vk_format(t->d.format, &f) || f.vk != f.ideal || f.expand_rgb || f.astc_bw) {
        warn_once(W_FORMAT, "copy of format %#x texture (decoded or expanded on upload): skipped", t->d.format);
        return 0;
    }
    s->bpb = nvn_fmt_bpb(t->d.format, &s->bw, &s->bh);
    s->img = write ? vk_texture_get_write(t) : vk_texture_get(t);
    if (!s->img && vk_texture_deferred()) return 0;
    if (!s->img || !s->bpb) {
        warn_once(W_FORMAT, "copy of format %#x texture without an image: skipped", t->d.format);
        return 0;
    }
    const VkTexImage *img = s->img;
    if (img->aspect & VK_IMAGE_ASPECT_COLOR_BIT) s->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    else if (img->aspect == VK_IMAGE_ASPECT_DEPTH_BIT) s->aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    else {
        warn_once(W_FORMAT, "copy of depth-stencil format %#x texture: skipped", t->d.format);
        return 0;
    }
    s->level = has_v && v->set_levels ? v->base_level : 0;
    s->layer0 = has_v && v->set_layers ? v->min_layer : 0;
    uint32_t lw = max1(img->width >> s->level), lh = max1(img->height >> s->level);
    int k = img->scale > 1 ? img->scale : 1;   // a larger shadow map: the game's region in its texels
    s->x = r->xoffset * k, s->y = r->yoffset * k, s->z = r->zoffset;
    s->nz = r->depth > 0 ? (uint32_t)r->depth : 1;
    s->w = r->width > 0 ? (uint32_t)r->width * k : defaults_to_level ? (s->x < (int32_t)lw ? lw - (uint32_t)s->x : 0) : 0;
    s->h = r->height > 0 ? (uint32_t)r->height * k : defaults_to_level ? (s->y < (int32_t)lh ? lh - (uint32_t)s->y : 0) : 0;
    int is3d = img->type == VK_IMAGE_TYPE_3D;
    uint32_t layers = is3d ? 1 : (uint32_t)s->z + s->nz, first = is3d ? 0 : s->layer0;
    if (s->level >= img->levels || s->x < 0 || s->y < 0 || s->z < 0 || !s->w || !s->h ||
        (uint64_t)s->x + s->w > lw || (uint64_t)s->y + s->h > lh || first + layers > img->layers ||
        (is3d && (uint64_t)s->z + s->nz > max1(img->depth >> s->level))) {
        warn_once(W_REGION, "copy region %d,%d,%d %ux%ux%u outside level %u of a %ux%u texture: skipped", s->x, s->y,
                  s->z, s->w, s->h, s->nz, s->level, img->width, img->height);
        return 0;
    }
    return 1;
}

static VkImageSubresourceLayers sub_layers(const Sub *s) {
    int is3d = s->img->type == VK_IMAGE_TYPE_3D;
    return (VkImageSubresourceLayers){s->aspect, s->level, is3d ? 0 : s->layer0 + (uint32_t)s->z, is3d ? 1 : s->nz};
}

static VkOffset3D sub_offset(const Sub *s) {
    return (VkOffset3D){s->x, s->y, s->img->type == VK_IMAGE_TYPE_3D ? s->z : 0};
}

static VkExtent3D sub_extent(const Sub *s) {
    return (VkExtent3D){s->w, s->h, s->img->type == VK_IMAGE_TYPE_3D ? s->nz : 1};
}

#include "vk_copy_buffer_image_pitch.inc"

// The envelope includes only padding between touched rows. The footprint records useful bytes separately.
static int buffer_side(const VkExec *ex, const Sub *s, uint64_t addr, BufferImagePitch *out, VkBufferImageCopy *c,
                       VkMemSpan *span) {
    BufferImagePitch pitch;
    int result = buffer_image_pitch(s->w, s->h, s->nz, s->bw, s->bh, s->bpb, ex->copy_stride, &pitch);
    if (result != COPY_PITCH_OK) {
        warn_once(W_REGION, "texture copy pitch does not fit the selected meaningful rows: skipped");
        return 0;
    }
    *out = pitch;
    VkMemSpan m;
    if (!addr || pitch.size > UINT64_MAX - addr || !vk_mem_resolve(addr, pitch.size, &m) ||
        m.avail < pitch.size || pitch.size > UINT64_MAX - m.offset) {
        warn_once(W_BUFFER, "texture copy buffer %#llx (%llu bytes) is not one backed span: skipped",
                  (unsigned long long)addr, (unsigned long long)pitch.size);
        return 0;
    }
    VK_MEM_PICK(m);
    *span = m;
    *c = (VkBufferImageCopy){.bufferOffset = m.offset, .bufferRowLength = pitch.row_length,
        .bufferImageHeight = pitch.image_height, .imageSubresource = sub_layers(s),
        .imageOffset = sub_offset(s), .imageExtent = sub_extent(s)};
    return 1;
}

static void present_transfer_write(VkExec *ex, const tex_t *texture, const Sub *target,
                                   VkImage source, unsigned kind) {
    if (!vk_present_observe_on() || target->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return;
    const VkTexImage *image = target->img;
    const RcRegistryPosition at = vk_exec_resource_position();
    const unsigned whole = !target->x && !target->y && !target->z && !target->level && !target->layer0 &&
                           target->nz == 1 && target->w == image->width && target->h == image->height;
    const VkPresentWriter writer = {.image = image->image, .source_image = source,
        .scene = at.scene, .ordinal = at.ordinal, .fence = ex->fence,
        .rect = {{target->x, target->y}, {target->w, target->h}}, .kind = kind,
        .level = target->level, .layer = target->layer0, .layers = target->nz, .whole = whole};
    vk_present_writer_observe(texture, &writer);
}

static void gpu_output_copy_destination(const Sub *s, unsigned full) {
    if (s->img->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32) return;
    const int whole = s->aspect == VK_IMAGE_ASPECT_COLOR_BIT && !s->level && !s->layer0 &&
        !s->x && !s->y && !s->z && s->nz == 1 && s->w == s->img->width && s->h == s->img->height;
    vk_gpu_output_note(s->img->image, whole ? full : GPU_OUTPUT_PARTIAL_COPY, 0);
    vk_native_image_output_effect(s->img->image, vk_exec_resource_position(), VK_NATIVE_OUTPUT_TRANSFER);
}

static void native_copy_destination(VkExec *ex, const Sub *s, VkNativeImageInit kind) {
    if (s->img->format != VK_FORMAT_R8G8B8A8_UNORM || s->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        s->level || s->layer0 || s->x || s->y || s->z || s->nz != 1 ||
        s->w != s->img->width || s->h != s->img->height) return;
    // This describes a recorded full destination. The copy's source lineage is still the compatibility path.
    vk_native_image_init(s->img->image, kind, vk_exec_resource_position(), ex->fence, 0);
}

#include "vk_copy_buffer_image_rows.inc"
#include "vk_copy_buffer_image_snapshot.inc"

static int transfer_view_format(const tex_t *original, const view_t *view, int authored,
                                VkFormat actual) {
    if (!authored || !view->set_format || view->format == original->d.format) return 1;
    TexVkFormat selected;
    return tex_vk_format(view->format, &selected) && selected.vk == actual &&
        selected.ideal == actual && !selected.expand_rgb && !selected.astc_bw;
}

static void depth_audit_transfer(const VkExec *ex, const char *kind, const tex_t *texture, const Sub *source,
                                 VkImage image, VkImageSubresourceLayers layers, VkOffset3D origin,
                                 VkExtent3D extent, int qualified) {
    if (source->img->format != VK_FORMAT_D32_SFLOAT || layers.aspectMask != VK_IMAGE_ASPECT_DEPTH_BIT) return;
    VkImageSubresourceRange sub = {layers.aspectMask, layers.mipLevel, 1, layers.baseArrayLayer, layers.layerCount};
    VkRect2D box = {{origin.x, origin.y}, {extent.width, extent.height}};
    VkExtent2D full = {max1(source->img->width >> layers.mipLevel), max1(source->img->height >> layers.mipLevel)};
    int whole = !origin.x && !origin.y && extent.width == full.width && extent.height == full.height;
    vk_depth_audit_later(ex, kind, texture, image, VK_NULL_HANDLE, source->img->format,
        VK_IMAGE_LAYOUT_GENERAL, sub, box, full, qualified, whole);
}

static void copy_buffer_image(VkExec *ex, const p_copy_b2t *p, int to_image) {
    const int before_resolve = ex->recorded;
    Sub s;
    if (!sub_resolve(p->tex, &p->view, p->has_view, &p->r, 1, to_image, &s)) return;
    int other_commands = ex->recorded != before_resolve || vk_dump_armed;
    vk_gpu_gap_note(to_image ? VK_GAP_COPY_B2T : VK_GAP_COPY_T2B, (uint64_t)s.w * s.h);
    if (s.img->scale > 1) {   // the buffer holds the game's texel count, the image more
        warn_once(W_REGION, "buffer copy of a shadow map enlarged by NX2NAVI_SHADOW_SCALE: skipped");
        return;
    }
    BufferImagePitch pitch;
    VkBufferImageCopy c;
    VkMemSpan m;
    if (!buffer_side(ex, &s, p->src, &pitch, &c, &m)) return;
    vk_mem_count(m.cls, to_image ? VK_MUSE_COPY_SRC : VK_MUSE_GPU_WRITE, pitch.row_bytes * pitch.rows);
    // EndRendering alone adds one command. Stand-in or tone-map copies add their own writes.
    const int pass_end = ex->recorded + !!ex->in_pass;
    vk_exec_pass_end(ex);
    other_commands |= ex->recorded != pass_end || ex->nfbl != 0;
    vk_exec_barrier(ex);
    if (to_image) vk_dlaa_hud_write(s.img->image);
    ImageRowsWrite *rows = NULL;
    const int padded_write = !to_image && buffer_image_runs(&pitch) > 1;
    VkTransferImageRead image_read = {.origin = "none", .reason = "encoded-region"};
    TexVkFormat format;
    const int exact_encoding = tex_vk_format(p->tex->d.format, &format) && s.img->format == format.vk &&
        transfer_view_format(p->tex, &p->view, p->has_view, s.img->format);
    if (!to_image && s.img->samples == 1 && !s.img->skip && s.aspect == s.img->aspect &&
        (s.img->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && exact_encoding)
        image_read = vk_texture_transfer_image_use(s.img, ex->fence);
    if (padded_write) rows = image_rows_begin(p->src, &pitch, &m, image_read.part != 0);
    uint64_t projected_rows = rows ? rows->projected : 0;
    Range *write = NULL;
    if (!to_image && !rows) {
        write = malloc(sizeof *write);
        if (!write) rt_fatal("vk: allocating texture readback disposition");
        ResourceRawReadback readback = {0};
        const int projected = image_read.part && !padded_write && vk_regular_raw_readback(p->src, pitch.size, &m, &readback);
        projected_rows = prepare_gpu_write(write, p->src, pitch.size, &m, projected ? &readback : NULL, !padded_write, 1);
    }

    const VkBufferImageCopy original_region = c;
    VkBuffer source_buffer = m.buffer;
    uint64_t source_part = 0;
    const char *source_decline = "view-or-selection";
    if (to_image && s.img->samples == 1 && s.img->aspect == s.aspect &&
        tex_vk_format(p->tex->d.format, &format) && s.img->format == format.vk &&
        (!p->has_view || !p->view.set_format || p->view.format == p->tex->d.format) &&
        (s.img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        (void)image_copy_source_snapshot(ex, p->src, &pitch, &m, &s, &c, &source_buffer, &source_part, &source_decline);
    if (to_image) {
        vkCmdCopyBufferToImage(ex->cb, source_buffer, s.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        image_copy_source_trace(p->src, &s, &pitch, &c, m.buffer, source_buffer, source_part, source_decline);
    } else {
        const VkImage input = image_read.part ? image_read.image : s.img->image;
        vkCmdCopyImageToBuffer(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, m.buffer, 1, &c);
        depth_audit_transfer(ex, "t2b", p->tex, &s, input, c.imageSubresource, c.imageOffset, c.imageExtent,
            image_read.part != 0);
        if (other_commands) resource_effects_emitted();
        vk_exec_graphics_buffer_effect_emitted(ex, p->src, &m, pitch.size);
        if (projected_rows) image_rows_host_barrier(ex, &m, pitch.size);
        image_copy_destination_trace(p->src, &s, &pitch, &m, &image_read, projected_rows);
    }
    transfer_census(to_image ? CENSUS_B2T : CENSUS_T2B, 1, "copy",
                    to_image ? NULL : &s, to_image ? &s : NULL, to_image ? &m : NULL, to_image ? NULL : &m,
                    &original_region, pitch.size, to_image ? p->src : s.img->addr, to_image ? s.img->addr : p->src);
    if (to_image) vk_exec_graphics_effect_emitted(ex);
    ex->recorded++;
    if (to_image) {
        if (s.img->bound) vk_native_placed_unknown_write_reason(s.img->image, "copy-buffer-to-image");
        vk_native_plane_attachment_discard(s.img->image);
        native_copy_destination(ex, &s, VK_NATIVE_INIT_BUFFER_COPY);
        present_transfer_write(ex, p->tex, &s, VK_NULL_HANDLE, PRESENT_WRITER_BUFFER_COPY);

        resource_image_written((uint64_t)(uintptr_t)s.img->image, s.img->addr);
        vk_texture_gpu_written(p->tex);
        gpu_output_copy_destination(&s, GPU_OUTPUT_COPY_BUFFER);
    }
    else if (rows) image_rows_end(ex, rows, &pitch, &m);
    else {
        image_rows_writeback(&pitch, &m);
        end_gpu_write(ex, write);
    }
}

/* A direct copy retains a single exact source and destination at the original command cut. */
typedef struct {
    const VkTexImage *image;
    VkImagePlane plane;
    RcRegistryPosition output;
    uint64_t physical_version, custody_part;
    int previous_graphics_part, defined;
    int projected;
} NativeTransferSource;


static const char *transfer_selection_reason(const p_copy_t2t *p, const Sub *s, const Sub *d,
                                              const VkImageCopy *copy) {
    if (copy->srcSubresource.aspectMask != copy->dstSubresource.aspectMask ||
        copy->srcSubresource.aspectMask != s->img->aspect ||
        copy->dstSubresource.aspectMask != d->img->aspect) return "aspect";
    if (s->img->image == d->img->image) return "same-image";
    if (s->img->type != VK_IMAGE_TYPE_2D || d->img->type != VK_IMAGE_TYPE_2D ||
        s->img->samples != 1 || d->img->samples != 1 || copy->extent.depth != 1 ||
        copy->srcSubresource.layerCount != 1 || copy->dstSubresource.layerCount != 1) return "native-shape";
    if (s->img->mirrored || d->img->mirrored ||
        !(s->img->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !(d->img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return "placement-or-usage";
    if (copy->srcSubresource.mipLevel || copy->dstSubresource.mipLevel ||
        copy->srcSubresource.baseArrayLayer || copy->dstSubresource.baseArrayLayer)
        return "unsupported-plane";
    if (!transfer_view_format(p->src, &p->sv, p->has_sv, s->img->format) ||
        !transfer_view_format(p->dst, &p->dv, p->has_dv, d->img->format)) return "view-reinterpretation";
    return NULL;
}

static NativeTransferSource transfer_source(const Sub *s, const p_copy_t2t *p, uint64_t fence, int allow_opaque) {
    NativeTransferSource retained = {0};
    RcRegistryPosition read = vk_exec_resource_position();
    retained.image = vk_texture_plane_load(p->src, NULL, 0, VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                           read, fence, s->img->image, &retained.plane, NULL);
    if (retained.image) {
        retained.projected = retained.defined = 1;
        retained.output = retained.plane.output;
        return retained;
    }
    if (!(s->img->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) return retained;
    uint64_t read_part = 0;
    RcRegistryNativeAttachment version = {0};
    retained.image = s->img->bound ?
        vk_texture_placed_transfer_load(p->src, s->img, read, fence, &retained.plane, &version, &read_part, allow_opaque) :
        vk_texture_attachment_load(p->src, s->img, read, fence, &retained.plane, &version, &read_part);
    if (retained.image && !version.version) {
        retained.custody_part = read_part;
    } else if (retained.image) {
        retained.physical_version = version.version;
        retained.defined = rc_registry_position_valid(version.initialized);
        retained.previous_graphics_part = s->img->bound && version.recording.part != read_part;
        retained.output = version.output;
    }
    return retained;
}

static void transfer_plane_decline(const char *reason, const p_copy_t2t *p,
                                   const Sub *s, const Sub *d, const VkImageCopy *copy) {
    if (!rt_knob("NATIVE_TRANSFER_TRACE", "0") || frame_step_world_us() < 0) return;
    static unsigned reports;
    if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) >= 8) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    rt_log("resource-core transfer-plane qualification copy=t2t result=%s scene=%llu ordinal=%llu "
           "src=%p dst=%p format=%u aspect=%u width=%u height=%u",
           reason, (unsigned long long)at.scene, (unsigned long long)at.ordinal,
           (void *)s->img->image, (void *)d->img->image, (unsigned)s->img->format, (unsigned)s->aspect,
           copy->extent.width, copy->extent.height);
    const Sub *sides[] = {s, d};
    const tex_t *textures[] = {p->src, p->dst};
    const view_t *views[] = {&p->sv, &p->dv};
    const unsigned has[] = {p->has_sv, p->has_dv};
    const VkImageSubresourceLayers layers[] = {copy->srcSubresource, copy->dstSubresource};
    const VkOffset3D origin[] = {copy->srcOffset, copy->dstOffset};
    for (unsigned side = 0; side < 2; ++side) {
        const VkTexImage *img = sides[side]->img;
        const tex_t *t = textures[side];
        const view_t *v = views[side];
        const VkImageSubresourceLayers sub = layers[side];
        VkNativeMapping map;
        VkNativeMappingResult topology = vk_native_mapping_probe(t, &map);
        VkTransferPlaneFact fact = {0};
        vk_texture_transfer_fact(img->image, at, vk_exec_recording_fence(), &fact);
        static const char *const fates[] = {"unknown", "active", "sealed", "handed", "completed", "canceled"};
        const char *fate = fact.fate < sizeof fates / sizeof fates[0] ? fates[fact.fate] : fates[0];
        rt_log("resource-core transfer-plane operand scene=%llu ordinal=%llu side=%s image=%p "
               "native_format=%u native_shape=%u,%u,%u,%u,%u,%u usage=%#x bound=%u mirrored=%u scale=%u "
               "native_rect=%d,%d,%d,%u,%u,%u native_subresource=%u,%u,%u,%u "
               "guest_serial=%llu guest_target=%d guest_format=%d guest_levels=%d "
               "view=%u view_target=%u,%d view_format=%u,%d view_levels=%u,%u,%u view_layers=%u,%u,%u "
               "map_result=%u mapping=%llu backing=%llu offset=%llu size=%llu native_memory=%p "
               "native_allocation_offset=%llu native_allocation_size=%llu birth=%llu owner=%llu "
               "initialization=%u,%llu,%llu plane_prior=%llu,%llu,%llu,%d "
               "physical_seed=%llu,%llu physical_prior=%llu,%llu,%llu,%llu,%d fate=%s last_observed_write=%llu,%llu",
               (unsigned long long)at.scene, (unsigned long long)at.ordinal, side ? "destination" : "source",
               (void *)img->image, (unsigned)img->format, img->width, img->height, img->depth,
               (unsigned)img->levels, (unsigned)img->layers, (unsigned)img->samples, (unsigned)img->usage,
               (unsigned)img->bound, (unsigned)img->mirrored, (unsigned)img->scale, origin[side].x, origin[side].y,
               origin[side].z, copy->extent.width, copy->extent.height, copy->extent.depth,
               (unsigned)sub.aspectMask, sub.mipLevel, sub.baseArrayLayer, sub.layerCount,
               (unsigned long long)t->serial, t->d.target, t->d.format, t->d.levels, has[side],
               (unsigned)v->set_target, v->target, (unsigned)v->set_format, v->format,
               (unsigned)v->set_levels, (unsigned)v->base_level, (unsigned)v->nlevels,
               (unsigned)v->set_layers, (unsigned)v->min_layer, (unsigned)v->nlayers,
               (unsigned)topology, (unsigned long long)(topology == VK_NATIVE_MAP_OK ? map.interval.mapping : 0),
               (unsigned long long)(topology == VK_NATIVE_MAP_OK ? map.interval.range.backing : 0),
               (unsigned long long)(topology == VK_NATIVE_MAP_OK ? map.interval.range.offset : 0),
               (unsigned long long)(topology == VK_NATIVE_MAP_OK ? map.interval.range.size : 0),
               (void *)fact.memory, (unsigned long long)fact.offset, (unsigned long long)fact.size,
               (unsigned long long)fact.birth, (unsigned long long)fact.owner, (unsigned)fact.initialization,
               (unsigned long long)fact.initial_position.scene, (unsigned long long)fact.initial_position.ordinal,
               (unsigned long long)fact.plane_output.scene, (unsigned long long)fact.plane_output.ordinal,
               (unsigned long long)fact.plane_part, fact.plane_completed,
               (unsigned long long)fact.physical_seed.scene, (unsigned long long)fact.physical_seed.ordinal,
               (unsigned long long)fact.physical_output.scene, (unsigned long long)fact.physical_output.ordinal,
               (unsigned long long)fact.physical_part, (unsigned long long)fact.physical_version, fact.physical_completed, fate,
               (unsigned long long)fact.last_effect.scene, (unsigned long long)fact.last_effect.ordinal);
    }
}

static void transfer_plane_receipt(const NativeTransferSource *source, const VkImagePlaneWrite *dest,
                                   const Sub *s, const Sub *d, int projected) {
    if (!rt_knob("NATIVE_TRANSFER_TRACE", "0")) return;
    // Keep separate budgets for startup and world. The receipt is emitted only after the registered copy output.
    static unsigned reported[2];
    const unsigned world = frame_step_world_us() >= 0;
    if (__atomic_fetch_add(&reported[world], 1, __ATOMIC_RELAXED) >= 24) return;
    rt_log("resource-core transfer-plane issued copy=t2t domain=%s world=%u format=%u aspect=%u "
           "scene=%llu ordinal=%llu part=%llu source_scene=%llu source_ordinal=%llu source_version=%llu "
           "source_image=%p source_owner=%llu source_birth=%llu source_mapping=%llu "
           "destination_image=%p destination_owner=%llu destination_birth=%llu destination_mapping=%llu "
           "sx=%d sy=%d dx=%d dy=%d w=%u h=%u full=%d definedness=%s synchronization=%s",
           source->image->bound || d->img->bound ? "pool-native" : projected ? "mapped" : "native-only", world, (unsigned)d->img->format, (unsigned)d->aspect,
           (unsigned long long)dest->output.scene, (unsigned long long)dest->output.ordinal,
           (unsigned long long)dest->batch, (unsigned long long)source->output.scene,
           (unsigned long long)source->output.ordinal, (unsigned long long)source->physical_version,
           (void *)source->image->image, (unsigned long long)source->plane.owner.id,
           (unsigned long long)source->plane.birth, (unsigned long long)source->plane.interval.mapping,
           (void *)d->img->image, (unsigned long long)dest->plane.owner.id,
           (unsigned long long)dest->plane.birth, (unsigned long long)dest->plane.interval.mapping,
           s->x, s->y, d->x, d->y, d->w, d->h, !dest->preserves, source->defined ? "known" : "opaque",
           source->previous_graphics_part ? "earlier-graphics-part" : "active-or-published");
}

static void copy_t2t(VkExec *ex, const p_copy_t2t *p) {
    Sub s, d;
    if (!sub_resolve(p->src, &p->sv, p->has_sv, &p->sr, 1, 0, &s)) return;
    if (!sub_resolve(p->dst, &p->dv, p->has_dv, &p->dr, 1, 1, &d)) return;
    d.nz = s.nz;
    vk_gpu_gap_note(VK_GAP_COPY_T2T, (uint64_t)s.w * s.h);
    int same_size = s.w == d.w && s.h == d.h;
    int same_format = s.img->format == d.img->format;
    if (s.img->samples != d.img->samples && !(s.img->samples > 1 && d.img->samples == 1 && same_size && same_format)) {
        warn_once(W_COPY, "texture copy between %u and %u samples: skipped", s.img->samples, d.img->samples);
        return;
    }
    if (s.aspect != d.aspect || (s.aspect != VK_IMAGE_ASPECT_COLOR_BIT && !same_format)) {
        warn_once(W_COPY, "texture copy between formats %#x and %#x: skipped", p->src->d.format, p->dst->d.format);
        return;
    }
    vk_dlaa_hud_write(d.img->image);
    VkImageSubresourceLayers sl = sub_layers(&s), dl = sub_layers(&d);
    vk_exec_pass_end(ex);
    vk_exec_barrier(ex);
    NativeTransferSource retained = {0};
    VkTransferCustodyPair pair = {0};
    VkImagePlaneWrite output = {0};
    int projected = 0;
    const VkImageCopy cp = {sl, sub_offset(&s), dl, sub_offset(&d), sub_extent(&s)};
    if (same_size && same_format && s.img->samples == d.img->samples) {
        // The original descriptor spelling has already resolved into these native subresources.
        // This command binds an image and subresource, so it does not require a Vulkan image view.
        const char *decline = transfer_selection_reason(p, &s, &d, &cp);
        const int identical = s.img->image == d.img->image && s.level == d.level &&
            s.layer0 == d.layer0 && s.nz == d.nz && s.z == d.z && s.x == d.x && s.y == d.y;
        if (s.img->format == VK_FORMAT_D32_SFLOAT && identical) return;
        if (s.img->bound && d.img->bound && vk_native_placed_overlap(s.img->image, d.img->image)) {
            if (s.img->format == VK_FORMAT_D32_SFLOAT) {
                // Vulkan cannot copy between overlapping selected placements. A separate exact source
                // representation is needed before this command can derive any destination contents.
                transfer_plane_decline("physical-alias", p, &s, &d, &cp);
                return;
            }
            if (!decline) decline = "physical-alias";
        }
        if (!decline) {
            const int whole_depth_placement = s.img->bound && s.img->format == VK_FORMAT_D32_SFLOAT &&
                !s.x && !s.y && !s.z && !d.x && !d.y && !d.z && s.w == s.img->width && s.h == s.img->height &&
                d.w == d.img->width && d.h == d.img->height;
            retained = transfer_source(&s, p, ex->fence, whole_depth_placement);
            if (retained.custody_part && !vk_texture_transfer_custody_pair(p->dst, d.img, &retained.plane,
                    retained.custody_part, ex->fence, &pair)) {
                retained.custody_part = 0;
                retained.image = NULL;
                decline = "destination-custody-unproved";
            }
            if (retained.image) {
                const VkImageSubresourceLayers dst = cp.dstSubresource;
                const int whole = !cp.dstOffset.x && !cp.dstOffset.y && !cp.dstOffset.z &&
                    cp.extent.width == max1(d.img->width >> dst.mipLevel) &&
                    cp.extent.height == max1(d.img->height >> dst.mipLevel);
                const VkImageSubresourceRange range = {dst.aspectMask, dst.mipLevel, 1, dst.baseArrayLayer, dst.layerCount};
                if (!vk_texture_plane_copy_prepare(p->dst, d.img, range, &retained.plane, retained.projected,
                                                   whole, ex->fence, &output, &projected) && !retained.custody_part)
                    decline = "destination-unproved";
            } else if (!decline) decline = "source-unproved";
        }
        if (decline) transfer_plane_decline(decline, p, &s, &d, &cp);
    }
    if (s.img->samples > 1 && d.img->samples == 1) {
        VkImageResolve rv = {sl, sub_offset(&s), dl, sub_offset(&d), sub_extent(&s)};
        vkCmdResolveImage(ex->cb, s.img->image, VK_IMAGE_LAYOUT_GENERAL, d.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
    } else if (same_size && same_format) {
        if (output.native && retained.previous_graphics_part) {
            // An earlier already handed graphics command can still be in flight. The queue-ordered
            // memory dependency makes both attachment writes and any ordered alias writes available.
            const VkMemoryBarrier2 memory = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
            const VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .memoryBarrierCount = 1, .pMemoryBarriers = &memory};
            vkCmdPipelineBarrier2(ex->cb, &dependency);
            ex->recorded++;
        }
        VkImage input = output.native || retained.custody_part ? retained.image->image : s.img->image;
        const VkImage destination = pair.destination.image ? pair.destination.image : d.img->image;
        vkCmdCopyImage(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, destination, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        depth_audit_transfer(ex, "t2t", p->src, &s, input, cp.srcSubresource, cp.srcOffset, cp.extent, output.native && retained.defined);
    } else {   // scaled or converting copy: nearest, or linear when asked for (colour only)
        int is3d = s.img->type == VK_IMAGE_TYPE_3D;
        VkImageBlit bl = {.srcSubresource = sl, .dstSubresource = dl};
        bl.srcOffsets[0] = sub_offset(&s);
        bl.srcOffsets[1] = (VkOffset3D){s.x + (int32_t)s.w, s.y + (int32_t)s.h, is3d ? s.z + (int32_t)s.nz : 1};
        bl.dstOffsets[0] = sub_offset(&d);
        bl.dstOffsets[1] = (VkOffset3D){d.x + (int32_t)d.w, d.y + (int32_t)d.h, is3d ? d.z + (int32_t)d.nz : 1};
        int linear = (p->flags & NVN_COPY_FLAGS_LINEAR_FILTER_BIT) && s.aspect == VK_IMAGE_ASPECT_COLOR_BIT;
        vkCmdBlitImage(ex->cb, s.img->image, VK_IMAGE_LAYOUT_GENERAL, d.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                       linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    }
    transfer_census(CENSUS_T2T, 1, s.img->samples > 1 && d.img->samples == 1 ? "resolve" :
                    same_size && same_format ? "copy" : "blit", &s, &d, NULL, NULL, NULL, 0,
                    s.img->addr, d.img->addr);
    vk_exec_graphics_effect_emitted(ex);
    ex->recorded++;
    int owned = output.native && (!retained.defined ? vk_native_plane_opaque_copy_issued(&output) :
        projected ? vk_texture_plane_issued(&output, OP_COPY_T2T) : vk_native_plane_copy_issued(&output));
    if (pair.destination.image) {
        const RcRegistryPosition read = vk_exec_resource_position();
        vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_IMAGE_COPY_CUSTODY,
            .operation=OP_COPY_T2T,.format=s.img->format,.width=cp.extent.width,
            .height=cp.extent.height,.depth=cp.extent.depth}, read.scene,read.ordinal + 1);
    }
    if (pair.destination.image && rt_knob("NATIVE_TRANSFER_TRACE", "0")) {
        static unsigned reports[2];
        const unsigned world = frame_step_world_us() >= 0;
        if (__atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) < 16) {
            const RcRegistryPosition at = vk_exec_resource_position();
            rt_log("resource-core transfer-custody issued copy=t2t world=%u scene=%llu ordinal=%llu part=%llu "
                   "source_image=%p source_birth=%llu source_owner=%llu source_mapping=%llu destination_image=%p "
                   "destination_birth=%llu destination_owner=%llu destination_mapping=%llu destination_bound=%u "
                   "src_memory=%p src_offset=%llu src_bytes=%llu dst_memory=%p dst_offset=%llu dst_bytes=%llu "
                   "output_registered=%d format=%u w=%u h=%u definedness=opaque", world, (unsigned long long)at.scene,
                   (unsigned long long)at.ordinal, (unsigned long long)retained.custody_part, (void *)retained.image->image,
                   (unsigned long long)retained.plane.birth, (unsigned long long)retained.plane.owner.id,
                   (unsigned long long)retained.plane.interval.mapping, (void *)pair.destination.image,
                   (unsigned long long)pair.plane.birth, (unsigned long long)pair.plane.owner.id,
                   (unsigned long long)pair.plane.interval.mapping, (unsigned)pair.destination.bound,
                   (void *)pair.source_memory, (unsigned long long)pair.source_offset, (unsigned long long)pair.source_bytes,
                   (void *)pair.destination_memory, (unsigned long long)pair.destination_offset,
                   (unsigned long long)pair.destination_bytes, owned, (unsigned)d.img->format, d.w, d.h);
        }
    }
    if (owned && !pair.destination.image) transfer_plane_receipt(&retained, &output, &s, &d, projected);
    if (!owned) {
        if (d.img->bound) vk_native_placed_unknown_write_reason(d.img->image, "copy-image-to-image");
        vk_native_plane_attachment_discard(d.img->image);
        vk_native_plane_revoke(d.img->image);
    }
    native_copy_destination(ex, &d, VK_NATIVE_INIT_IMAGE_COPY);
    present_transfer_write(ex, p->dst, &d, s.img->image, PRESENT_WRITER_IMAGE_COPY);

    if (pair.destination.image) vk_texture_transfer_custody_written(d.img, pair.destination.image);
    else {
        resource_image_written((uint64_t)(uintptr_t)d.img->image, d.img->addr);
        vk_texture_gpu_written(p->dst);
    }
    gpu_output_copy_destination(&d, GPU_OUTPUT_COPY_IMAGE);
    static int lg = -1;
    if (lg < 0) lg = rt_knob("LOG_RCOND", "0");
    if (lg == 2 && (d.img->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && d.w >= 1600)
        rt_log("SEQ depth copy %#llx -> %#llx", (unsigned long long)s.img->addr, (unsigned long long)d.img->addr);
}

// ---- buffer to buffer

static void regular_device_destination(uint64_t address, uint64_t bytes, const VkMemSpan *span,
                                       VkRegularDeviceRead *write) {
    *write = (VkRegularDeviceRead){0};
    if (!vk_regular_device_read(address, bytes, span, vk_exec_resource_position(), write)) return;
    if (!write->interval.mapping || !resource_effects_buffer_prepare_intervals(&write->interval, 1, 0)) {
        vk_regular_device_owner_release(write->owner, write->storage_kind);
        *write = (VkRegularDeviceRead){0};
        return;
    }
    resource_effects_buffer_prepare_native(&write->interval, 1, address, regular_buffer_location(write));
}

static void copy_b2b(VkExec *ex, const p_copy_b2b *p) {
    uint64_t src = p->src, dst = p->dst, left = p->size;
    vk_gpu_gap_note(VK_GAP_COPY_B2B, p->size);
    int started = 0;
    while (left) {
        VkMemSpan s, d;
        if (!vk_mem_resolve(src, 1, &s) || !vk_mem_resolve(dst, 1, &d)) {
            warn_once(W_BUFFER, "buffer copy %#llx -> %#llx (%llu bytes) leaves backed memory: rest skipped",
                      (unsigned long long)p->src, (unsigned long long)p->dst, (unsigned long long)p->size);
            break;
        }
        uint64_t n = left < s.avail ? left : s.avail;
        if (n > d.avail) n = d.avail;
        VK_MEM_PICK(s);
        VK_MEM_PICK(d);
        if (s.buffer == d.buffer && s.offset < d.offset + n && d.offset < s.offset + n) {
            warn_once(W_OVERLAP, "buffer copy %#llx -> %#llx overlaps within one buffer: skipped",
                      (unsigned long long)p->src, (unsigned long long)p->dst);
            break;
        }
        if (!started) vk_exec_pass_end(ex), vk_exec_barrier(ex), started = 1;
        VkBufferCopy bc = {s.offset, d.offset, n};
        VkRegularDeviceRead source_read = {0}, destination = {0};
        ResourceRawReadback readback = {0};
        int raw_destination = 0;
        if (regular_device_prepare_input(src, n, &s, vk_exec_resource_position(), &source_read) &&
            source_read.ordered_result) {
            regular_device_destination(dst, n, &d, &destination);
            raw_destination = n == p->size && !d.alloc && !nvn_gpu_only(dst);
            if (raw_destination) vk_regular_raw_readback(dst, n, &d, &readback);
        }
        const int requested_readback = readback.owner != NULL;
        Range *write = begin_gpu_write_qualified(dst, n, &d, raw_destination ? &readback : NULL);
        vkCmdCopyBuffer(ex->cb, s.buffer, d.buffer, 1, &bc);
        transfer_census(CENSUS_B2B, src == p->src, "copy", NULL, NULL, &s, &d, NULL, n, src, dst);
        if (requested_readback) {
            VkBufferMemoryBarrier2 barrier = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = d.buffer, .offset = d.offset, .size = n,
            };
            VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &barrier};
            vkCmdPipelineBarrier2(ex->cb, &dependency);
            ex->recorded++;
        }
        regular_device_bound(&source_read, REGULAR_DEVICE_COPY_SOURCE, 0);
        vk_exec_graphics_effect_emitted(ex);
        end_gpu_write(ex, write);
        regular_device_bound(&destination, REGULAR_DEVICE_COPY_DESTINATION, 0);
        vk_mem_gpu_wrote(&d, n);
        ex->recorded++;
        vk_mem_count(s.cls, VK_MUSE_COPY_SRC, n);
        vk_mem_count(d.cls, VK_MUSE_GPU_WRITE, n);
        src += n, dst += n, left -= n;
    }
}

// ---- buffer fills (ClearBuffer, and ReportValue as a 4-byte one): vkCmdFillBuffer in GPU order after a full
// barrier, so the value lands after earlier work, as NVN's semaphore release does; CPU-visible ranges go to
// vk_guest_written at the fence, as copies do. Works in CPU-invisible pools.

static void clear_buf(VkExec *ex, const p_clear_buf *p) {
    if ((p->addr | p->size) & 3) {
        warn_once(W_BUFFER, "buffer fill at %#llx of %llu bytes is not 4-byte aligned: skipped", (unsigned long long)p->addr,
                  (unsigned long long)p->size);
        return;
    }
    uint64_t dst = p->addr, left = p->size;
    vk_gpu_gap_note(VK_GAP_CLEAR_BUF, p->size);
    int started = 0;
    while (left) {
        VkMemSpan d;
        if (!vk_mem_resolve(dst, 1, &d) || d.offset % 4) {
            warn_once(W_BUFFER, "buffer fill at %#llx (%llu bytes) leaves backed memory: rest skipped",
                      (unsigned long long)p->addr, (unsigned long long)p->size);
            break;
        }
        uint64_t n = left < d.avail ? left : d.avail & ~3ull;
        if (!n) break;
        if (!started) vk_exec_pass_end(ex), vk_exec_barrier(ex), started = 1;
        VK_MEM_PICK(d);
        Range *write = begin_gpu_write(dst, n, &d);
        VkRegularDeviceRead fill;
        regular_device_destination(dst, n, &d, &fill);
        vkCmdFillBuffer(ex->cb, d.buffer, d.offset, n, p->value);
        // A VRAM mirror's guest copy is filled too, at once: atomics through the device address table count in both
        // copies (translator patch 0036), and a counter reset here must start from the same value in both.
        VkBuffer twin = vk_mem_guest_twin(&d);
        if (twin) vkCmdFillBuffer(ex->cb, twin, d.offset, n, p->value), ex->recorded++;
        vk_exec_graphics_effect_emitted(ex);
        end_gpu_write(ex, write);
        regular_device_bound(&fill, REGULAR_DEVICE_FILL, 0);
        vk_mem_gpu_wrote(&d, n);
        ex->recorded++;
        vk_mem_count(d.cls, VK_MUSE_GPU_WRITE, n);
        dst += n, left -= n;
    }
}

// ---- texture clears

static int int_format(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8_SINT:
    case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32:
        return 1;
    default: return 0;
    }
}

// Whole levels only (vkCmdClear*Image has no rectangle); partial regions, channel masks and a view that reinterprets
// the format are skipped.
static void clear_tex(VkExec *ex, const p_clear_tex *p) {
    const tex_t *t = p->tex;
    if (!t) return;
    Sub s;
    if (!sub_resolve(t, &p->view, p->has_view, &p->r, 1, 1, &s)) return;
    const VkTexImage *img = s.img;
    int is3d = img->type == VK_IMAGE_TYPE_3D;
    uint32_t lw = max1(img->width >> s.level), lh = max1(img->height >> s.level);
    vk_gpu_gap_note(VK_GAP_CLEAR_TEX, (uint64_t)lw * lh);
    int reformat = p->has_view && p->view.set_format && p->view.format != t->d.format;
    if (s.x || s.y || s.w != lw || s.h != lh || (p->mask & 0xf) != 0xf || reformat ||
        (is3d && (s.z || s.nz != max1(img->depth >> s.level)))) {
        warn_once(W_CLEAR, "texture clear of region %d,%d %ux%u mask %#x (level %ux%u, view format change %d): skipped",
                  s.x, s.y, s.w, s.h, p->mask, lw, lh, reformat);
        return;
    }
    VkImageSubresourceRange rng = {img->aspect, s.level, 1, is3d ? 0 : s.layer0 + (uint32_t)s.z, is3d ? 1 : s.nz};
    VkImagePlaneWrite retained = {0};
    if (img->aspect & VK_IMAGE_ASPECT_COLOR_BIT) {
        rng.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        VkClearColorValue cv;
        memcpy(&cv, &p->c, sizeof cv);
        if (int_format(img->format) != (p->is_uint != 0)) {
            // A value of the other kind that is all zero bits (0.0f is) is the same clear either way: Ocarina clears its
            // rg16ui edge map (480x270) with a float 0 each frame, and skipped, the post chain's edge classification
            // read the previous frames' edges. Other values stay skipped.
            if (cv.uint32[0] | cv.uint32[1] | cv.uint32[2] | cv.uint32[3]) {
                warn_once(W_CLEAR, "texture clear value kind (uint %d) does not match format %d: skipped", p->is_uint,
                          (int)img->format);
                return;
            }
        }
        vk_exec_pass_end(ex);
        vk_exec_barrier(ex);
        vk_dlaa_hud_write(img->image);
        vk_texture_plane_clear_prepare(t, img, rng, ex->fence, &retained);
        vkCmdClearColorImage(ex->cb, img->image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rng);
        present_transfer_write(ex, t, &s, VK_NULL_HANDLE, PRESENT_WRITER_CLEAR);

    } else {
        int both = (img->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && (img->aspect & VK_IMAGE_ASPECT_STENCIL_BIT);
        VkClearDepthStencilValue dv = {0, 0};
        if (img->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) dv.depth = p->c.f[0];
        if (img->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) dv.stencil = both ? p->c.u[1] : p->c.u[0];
        vk_exec_pass_end(ex);
        vk_exec_barrier(ex);
        vk_texture_plane_clear_prepare(t, img, rng, ex->fence, &retained);
        vkCmdClearDepthStencilImage(ex->cb, img->image, VK_IMAGE_LAYOUT_GENERAL, &dv, 1, &rng);
    }
    vk_exec_graphics_effect_emitted(ex);
    ex->recorded++;
    if (!vk_texture_plane_issued(&retained, OP_CLEAR_TEX)) {
        if (img->bound) vk_native_placed_unknown_write_reason(img->image, "clear-texture-rejected");
        vk_native_plane_attachment_discard(img->image);
        vk_native_plane_revoke(img->image);
        resource_image_written((uint64_t)(uintptr_t)img->image, img->addr);
    }
    vk_texture_gpu_written(t);
    if (img->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && img->type == VK_IMAGE_TYPE_2D &&
        img->aspect == VK_IMAGE_ASPECT_COLOR_BIT && img->levels == 1 && img->layers == 1 &&
        img->samples == 1 && !rng.baseMipLevel && !rng.baseArrayLayer && rng.layerCount == 1)
    {
        vk_gpu_output_note(img->image, GPU_OUTPUT_CLEAR, 0);
        vk_native_image_output_effect(img->image, vk_exec_resource_position(), VK_NATIVE_OUTPUT_TRANSFER);
    }
    if (img->format == VK_FORMAT_R8G8B8A8_UNORM && img->type == VK_IMAGE_TYPE_2D &&
        img->aspect == VK_IMAGE_ASPECT_COLOR_BIT && img->levels == 1 && img->layers == 1 &&
        img->samples == 1 && !rng.baseMipLevel && !rng.baseArrayLayer && rng.layerCount == 1)
        vk_texture_native_clear(t, img->image, ex->fence, vk_exec_resource_position());
}

// ---- parallel groups (vk_exec.c): the CPU side in the front pass, the rest in the workers

// The front pass, in the order of the stream, before the workers record (vk_exec_xfer_group on): a counter report or
// reset (completion callbacks, pending entries, the occlusion segments and counting), a render enable and a render
// condition (decided here, on the reports replayed so far). Returns the condition's decision: 1 renders.
int vk_exec_xfer_front(VkExec *fx, uint32_t op, const void *payload) {
    switch (op) {
    case OP_REPORT_COUNTER: report_counter(fx, payload); return 1;
    case OP_RESET_COUNTER: reset_counter(fx, payload); return 1;
    case OP_RENDER_ENABLE: fx->render_disabled = !((const p_flag *)payload)->value; return 1;
    case OP_RENDER_COND:
        fx->render_cond = *(const p_render_cond *)payload;
        fx->has_render_cond = 1;
        fx->render_disabled = !cond_enabled(payload);
        return !fx->render_disabled;
    default: rt_fatal("vk: op %s has no front pass", nvn_op_name(op));
    }
    return 1;
}

// A worker: what the front pass left, in its chunk. The contact shadows' pass (vk_contact_flush) is recorded where
// the replay would, once every earlier chunk of the group is done.
static void xfer_worker(VkExec *ex, uint32_t op, const void *payload) {
    if (op != OP_RENDER_ENABLE && vk_contact_pending()) vk_exec_turn(), vk_contact_flush(ex);
    switch (op) {
    case OP_REPORT_COUNTER: case OP_RESET_COUNTER: {
        int type = op == OP_REPORT_COUNTER ? (int)((const p_report_counter *)payload)->type
                                           : (int)((const p_reset_counter *)payload)->type;
        if (type != NVN_COUNTER_TYPE_SAMPLES_PASSED || !oq_ready()) break;
        oq_close(ex);   // into the segment this op ends; the next queries go to the next one
        XW.seg++;
        if (op == OP_RESET_COUNTER) XW.counting = 1, XW.reported = 0;
        else {
            if (XW.reported) XW.keep = 1;   // as oq_report
            XW.reported = 1;
            if (!XW.keep) XW.counting = 0;
        }
        break;
    }
    case OP_RENDER_ENABLE: ex->render_disabled = !((const p_flag *)payload)->value; break;
    case OP_RENDER_COND:
        ex->render_cond = *(const p_render_cond *)payload;
        ex->has_render_cond = 1;
        if (XW.i >= XW.ncond) rt_fatal("vk: a replay worker met more render conditions than its front pass decided");
        ex->render_disabled = !XW.cond[XW.i++];
        break;
    default: rt_fatal("vk: op %s in a parallel group", nvn_op_name(op));
    }
}

static void op_xfer_impl(VkExec *ex, uint32_t op, const void *payload) {
    if (XW.on) return xfer_worker(ex, op, payload);
    if (op != OP_RENDER_ENABLE && op != OP_SIGNAL_EVENT) {
        const int before_contact = ex->recorded;
        vk_contact_flush(ex);
        if (op == OP_COPY_T2B && before_contact != ex->recorded) resource_effects_emitted();
    }
    switch (op) {
    case OP_COPY_B2B: copy_b2b(ex, payload); break;
    case OP_COPY_B2T: copy_buffer_image(ex, payload, 1); break;
    case OP_COPY_T2B: copy_buffer_image(ex, payload, 0); break;   // p_copy_b2t: src holds the destination address
    case OP_COPY_T2T: copy_t2t(ex, payload); break;
    case OP_CLEAR_TEX: clear_tex(ex, payload); break;
    case OP_SIGNAL_EVENT: signal_event(ex, payload); break;
    case OP_REPORT_COUNTER: report_counter(ex, payload); break;
    case OP_RESET_COUNTER: reset_counter(ex, payload); break;
    case OP_CLEAR_BUF: clear_buf(ex, payload); break;
    case OP_RENDER_ENABLE: ex->render_disabled = !((const p_flag *)payload)->value; break;
    case OP_RENDER_COND:
        ex->render_cond = *(const p_render_cond *)payload;
        ex->has_render_cond = 1;
        ex->render_disabled = !cond_enabled(payload);
        break;
    default: rt_fatal("vk: op %s is not a transfer", nvn_op_name(op));
    }
}

// NX2NAVI_REPLAY_TIME: see the note over vk_exec_op_draw in vk_exec_draw.c; transfers are the third kind.
void vk_exec_op_xfer(VkExec *ex, uint32_t op, const void *payload) {
    RESOURCE_IMAGE_SCOPE(image_writes, ex->fence);
    static int on = -1;
    if (on < 0) on = cfg_bool("NX2NAVI_REPLAY_TIME");
    if (!on) { op_xfer_impl(ex, op, payload); return; }
    uint64_t t0 = plat_now_ns();
    op_xfer_impl(ex, op, payload);
    perf_replay_op_at(PERF_RP_XFER, op, plat_now_ns() - t0);
}

// Metadata-only output declarations. Texture outputs conservatively cover their entire original storage; this
// creates authority, not a claim that every byte changed. Buffer image copies use their actual row-pitch formula.
static int effect_emit_range(VkExecEffectEmit emit, void *ctx, uint64_t addr, uint64_t size,
                             RcRegistryWriterKind kind) {
    if (!size) return 1;
    if (!addr || addr > UINT64_MAX - size) return 0;
    emit(ctx, addr, size, kind);
    return 1;
}
static int effect_emit_texture(VkExecEffectEmit emit, void *ctx, const tex_t *t) {
    return !t || effect_emit_range(emit, ctx, (uint64_t)(uintptr_t)t->mem, t->L.size, RC_REGISTRY_IMAGE);
}
int vk_exec_xfer_effects(VkExec *ex, uint32_t op, const void *payload, VkExecEffectEmit emit, void *ctx) {
    switch (op) {
    case OP_COPY_B2B: {
        const p_copy_b2b *p = payload;
        return effect_emit_range(emit, ctx, p->dst, p->size, RC_REGISTRY_BUFFER);
    }
    case OP_CLEAR_BUF: {
        const p_clear_buf *p = payload;
        if ((p->addr | p->size) & 3) return 1; // clear_buf rejects this command before recording.
        return effect_emit_range(emit, ctx, p->addr, p->size, RC_REGISTRY_BUFFER);
    }
    case OP_UPDATE_UB: {
        const p_update_ub *p = payload;
        return effect_emit_range(emit, ctx, p->dst, p->size, RC_REGISTRY_BUFFER);
    }
    case OP_COPY_B2T:
        return effect_emit_texture(emit, ctx, ((const p_copy_b2t *)payload)->tex);
    case OP_COPY_T2T:
        return effect_emit_texture(emit, ctx, ((const p_copy_t2t *)payload)->dst);
    case OP_CLEAR_TEX:
        return effect_emit_texture(emit, ctx, ((const p_clear_tex *)payload)->tex);
    case OP_COPY_T2B: {
        const p_copy_b2t *p = payload;
        if (!p->tex) return 1;
        int bw, bh, bpb = nvn_fmt_bpb(p->tex->d.format, &bw, &bh);
        // A defaulted extent depends on the resolved representation, which this metadata pass cannot assume.
        // Positive explicit extents determine the buffer bytes independently; scaled copies are skipped by emission.
        if (!bpb || bw <= 0 || bh <= 0 || p->r.width <= 0 || p->r.height <= 0) return 0;
        const uint32_t nz = p->r.depth > 0 ? (uint32_t)p->r.depth : 1;
        BufferImagePitch pitch;
        int result = buffer_image_pitch((uint32_t)p->r.width, (uint32_t)p->r.height, nz,
                                        bw, bh, bpb, ex->copy_stride, &pitch);
        if (result != COPY_PITCH_OK) return result == COPY_PITCH_INVALID;
        if (pitch.size > UINT64_MAX - p->src) return 0;
        const uint64_t runs = buffer_image_runs(&pitch), bytes = buffer_image_run_bytes(&pitch);
        if (runs > COPY_PUBLIC_ROW_LIMIT) return effect_emit_range(emit, ctx, p->src, pitch.size, RC_REGISTRY_BUFFER);
        for (uint64_t i = 0; i < runs; ++i)
            if (!effect_emit_range(emit, ctx, p->src + i * pitch.stride, bytes, RC_REGISTRY_BUFFER)) return 0;
        return 1;
    }
    case OP_REPORT_COUNTER: {
        const p_report_counter *p = payload;
        if (nvn_gpu_only(p->addr)) return 1;
        return effect_emit_range(emit, ctx, p->addr, sizeof(NVNcounterData), RC_REGISTRY_BUFFER);
    }
    case OP_SIGNAL_EVENT:
        return effect_emit_range(emit, ctx, (uint64_t)(uintptr_t)((const p_signal_event *)payload)->val,
                                 sizeof(uint32_t), RC_REGISTRY_BUFFER);
    case OP_RESET_COUNTER: case OP_RENDER_ENABLE: case OP_RENDER_COND: return 1;
    default: return 0;
    }
}
