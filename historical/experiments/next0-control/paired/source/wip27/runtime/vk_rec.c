// The recorder thread: see vk_rec.h. One producer (the submitting thread, between rec_begin and rec_end) and one
// consumer (the recorder) share a ring of 64-bit words. A packet is a header word (op, length in words) and the
// call's arguments; pointers name inline data or explicitly retained immutable submission data. A packet never wraps:
// one that does not fit before the end is preceded by a pad. The producer publishes head after a completed packet or
// bounded operation batch; the recorder advances tail, which the producer waits on when the ring is
// full and in rec_drain. While a part is recorded the recorder spins on head; idle, it sleeps on an event, and a sleep
// that ends with nothing new goes on without spinning first. The producer wakes a sleeping recorder once: it takes the
// sleeping flag back itself, so the packets it makes while the recorder is still waking cost no further system call.
// head, tail and the producer's own words sit on cache lines of their own: the producer writes head and its counters
// per packet while the recorder reads head in its spin, and the recorder writes tail.
#define VK_REC_IMPL
#include <immintrin.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "vk.h"
#include "paired_guest_probe.h"
#include "vk_named_record.h"
#include "replay_phase_trace.h"
#include "replay_work_trace.h"
#include "platform/platform.h"

#define RING_WORDS (1u << 21)   // 16 MiB: a part of a submission is ~1-2 MiB of packets in the town
static uint64_t ring[RING_WORDS];
static _Alignas(64) volatile uint64_t head;   // words published by the producer
static _Alignas(64) volatile uint64_t tail;   // words consumed by the recorder
static volatile int32_t sleeping;         // the recorder waits for wake_ev
static PlatEvent wake_ev;              // auto-reset
static _Alignas(64) uint64_t put_h;    // producer: words written (published up to head)
static uint64_t published_h;          // producer's copy of head, avoiding a consumer-shared read on each packet
static uint32_t unpublished_packets;
static _Thread_local uint32_t batch_depth;
#define BATCH_WORDS 512u              // publish at 4 KiB or 32 packets, or when the outer operation ends
#define BATCH_PACKETS 32u
static uint64_t tail_seen;             // producer: tail as it last read it (wait_space); tail only grows
static VkCommandBuffer rec_cb;         // the part being recorded (set while the recorder is idle)
static int rec_live;                   // producer: rec_begin started the recorder for rec_cb
static PlatThread *rec_thread;
static int rec_prio;                   // the submitting thread's priority, which the recorder takes
static int rec_chk;                    // NX2NAVI_REC_CHECK (rec_check_handle)
static uint64_t rec_delay_ns;          // NX2NAVI_REC_DELAY_US (rec_main)
static volatile uint64_t part_h0;      // put_h at rec_begin: where the packets of the part being recorded start
static volatile uint64_t part_fence;   // the value of the part being recorded (rec_begin)

// Producer statistics, logged by rec_stats_log.
static struct {
    uint64_t packets, words, drains, fallbacks, drain_ns, full_waits, parts, parts_on;
    uint64_t retained_pushes, retained_bytes, publication_deferrals, publications;
} RS_;
static volatile uint64_t full_ns_all, drain_ns_all;   // since the start, for rec_wait_totals (never reset)

enum {
    R_PAD, R_BeginQuery, R_BeginRendering, R_BindDescriptorSets, R_BindIndexBuffer, R_BindPipeline, R_BindVertexBuffers2,
    R_BlitImage, R_ClearAttachments, R_ClearColorImage, R_ClearDepthStencilImage, R_CopyBuffer, R_CopyBufferToImage,
    R_CopyImage, R_CopyImageToBuffer, R_Dispatch, R_DispatchIndirect, R_Draw, R_DrawIndexed, R_DrawIndexedIndirect,
    R_EndQuery, R_EndRendering, R_ExecuteCommands, R_FillBuffer, R_PipelineBarrier2, R_PushConstants, R_ResetQueryPool, R_ResolveImage,
    R_SetBlendConstants, R_SetCullMode, R_SetDepthBias, R_SetDepthBiasEnable, R_SetDepthCompareOp, R_SetDepthTestEnable,
    R_SetDepthWriteEnable, R_SetFrontFace, R_SetPrimitiveRestartEnable, R_SetPrimitiveTopology,
    R_SetRasterizerDiscardEnable, R_SetScissorWithCount, R_SetStencilCompareMask, R_SetStencilOp, R_SetStencilReference,
    R_SetStencilTestEnable, R_SetStencilWriteMask, R_SetViewportWithCount, R_WriteTimestamp, R_WriteTimestamp2,
    R_PushTpl, R_Push, R_VertexInput, R_Bool, R_PolygonMode, R_BlendEnable, R_BlendEquation, R_WriteMask, R_EndCb,
    R_PassMark, R_DrawMesh, R_DrawMeshInd, R_ShadingRate, R_DrawIndirect,
};

static uint64_t now_ns(void) { return plat_now_ns(); }

// ---- consumer

static void exec_packet(VkCommandBuffer cb, uint32_t op, void *p);

// Some packets point into their own copied arguments. A tape grows by adding stable pages.
#define NAMED_RECORD_PAGE_WORDS 4096u
#define NAMED_RECORD_TAPE_WORDS (1u << 18)
#define NAMED_RECORD_INDIRECT (1u << 16)
_Static_assert(R_DrawIndirect < 256, "paired tape op fits in eight bits");
typedef struct NamedRecordPage {
    struct NamedRecordPage *next;
    size_t used, size;
    uint64_t words[];
} NamedRecordPage;

struct VkNamedRecordTape {
    VkCommandBuffer cb;
    NamedRecordPage *first, *last, *spare;
    uint64_t owner_ns, *last_draw;
    size_t words;
};
static _Thread_local VkNamedRecordTape *named_tape;

static int named_record_is_draw(uint32_t op) {
    return op == R_Draw || op == R_DrawIndexed || op == R_DrawIndexedIndirect ||
        op == R_DrawIndirect || op == R_DrawMesh || op == R_DrawMeshInd;
}

static void named_record_flush(VkNamedRecordTape *tape, uint64_t *draws, uint64_t *indirect, unsigned lane) {
    while (tape->first) {
        NamedRecordPage *p = tape->first;
        for (size_t at = 0; at < p->used;) {
            const uint64_t w = p->words[at];
            const uint32_t op = (uint32_t)(w & 0xff);
            const uint32_t draw_id = (uint32_t)((w >> 8) & 0xff) | (uint32_t)((w >> 17) & 0xfff) << 8;
            if (draw_id) {
                const uint32_t previous = pg_context_only(draw_id, lane);
                pg_issue(1);
                const uint64_t paired_issue = pg_start();
                exec_packet(tape->cb, op, &p->words[at + 1]);
                pg_stop(paired_issue, PG_DRAW_ISSUE);
                pg_leave(previous);
            } else exec_packet(tape->cb, op, &p->words[at + 1]);
            *draws += named_record_is_draw(op);
            *indirect += (w & NAMED_RECORD_INDIRECT) != 0;
            at += w >> 32;
        }
        tape->first = p->next;
        if (p->size == NAMED_RECORD_PAGE_WORDS) {
            p->next = tape->spare;
            tape->spare = p;
        } else free(p);
    }
    tape->last = NULL;
    tape->last_draw = NULL;
    tape->words = 0;
}

int vk_named_record_available(void) {
    return rec_live && !rec_chk && !rec_delay_ns;
}

void vk_named_record_begin(VkNamedRecordTape **slot, VkCommandBuffer cb) {
    if (named_tape || !cb) rt_fatal("vk_rec: invalid named recording tape start");
    if (!*slot && !(*slot = calloc(1, sizeof **slot))) rt_fatal("vk_rec: named recording tape allocation");
    if ((*slot)->cb || (*slot)->first) rt_fatal("vk_rec: reuse of a live named recording tape");
    (*slot)->cb = cb;
    (*slot)->owner_ns = 0;
    named_tape = *slot;
}

void vk_named_record_detach(VkNamedRecordTape *tape) {
    if (!tape || named_tape != tape) rt_fatal("vk_rec: invalid named recording tape handoff");
    named_tape = NULL;
}

void vk_named_record_note_indirect(VkCommandBuffer cb) {
    if (named_tape && named_tape->cb == cb && named_tape->last_draw)
        *named_tape->last_draw |= NAMED_RECORD_INDIRECT;
}

static uint64_t named_record_run(VkNamedRecordTape *tape, uint64_t *draws, uint64_t *indirect) {
    if (named_tape || !tape || !tape->cb) rt_fatal("vk_rec: invalid named recording tape consumer");
    const uint64_t start = now_ns();
    named_record_flush(tape, draws, indirect, PG_NAMED_WORKER);
    if (vkEndCommandBuffer(tape->cb) != VK_SUCCESS) rt_fatal("vk_rec: named recording command buffer end");
    tape->cb = VK_NULL_HANDLE;
    return now_ns() - start;
}

uint64_t vk_named_record_owner_ns(const VkNamedRecordTape *tape) { return tape->owner_ns; }

void vk_named_record_publish(VkNamedRecordQueue *queue, VkNamedRecordJob *job) {
    const uint64_t queued = __atomic_load_n(&queue->queued, __ATOMIC_RELAXED);
    if (queued - __atomic_load_n(&queue->taken, __ATOMIC_ACQUIRE) >= VK_NAMED_RECORD_LANES)
        rt_fatal("vk_rec: named recording queue capacity");
    queue->slots[queued % VK_NAMED_RECORD_LANES] = job;
    __atomic_store_n(&queue->queued, queued + 1, __ATOMIC_SEQ_CST);
}

int vk_named_record_pending(const VkNamedRecordQueue *queue) {
    return __atomic_load_n(&queue->taken, __ATOMIC_SEQ_CST) < __atomic_load_n(&queue->queued, __ATOMIC_SEQ_CST);
}

int vk_named_record_take(VkNamedRecordQueue *queue) {
    uint64_t take = __atomic_load_n(&queue->taken, __ATOMIC_ACQUIRE);
    while (take < __atomic_load_n(&queue->queued, __ATOMIC_ACQUIRE)) {
        if (!__atomic_compare_exchange_n(&queue->taken, &take, take + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        VkNamedRecordJob *job = queue->slots[take % VK_NAMED_RECORD_LANES];
        job->worker_draws = job->indirect_draws = 0;
        job->elapsed_ns = named_record_run(job->tape, &job->worker_draws, &job->indirect_draws);
        __atomic_store_n(&job->done, 1, __ATOMIC_RELEASE);
        return 1;
    }
    return 0;
}

static void named_record_flush_on_owner(void) {
    const uint64_t start = now_ns();
    uint64_t draws = 0, indirect = 0;
    named_record_flush(named_tape, &draws, &indirect, PG_OWNER);
    named_tape->owner_ns += now_ns() - start;
}

static void *named_record_put(VkNamedRecordTape *tape, uint32_t op, uint64_t words) {
    if (tape->words && tape->words + words > NAMED_RECORD_TAPE_WORDS) named_record_flush_on_owner();
    NamedRecordPage *p = tape->last;
    if (!p || words > p->size - p->used) {
        p = words <= NAMED_RECORD_PAGE_WORDS ? tape->spare : NULL;
        if (p) tape->spare = p->next;
        else {
            const size_t size = words > NAMED_RECORD_PAGE_WORDS ? words : NAMED_RECORD_PAGE_WORDS;
            p = malloc(sizeof *p + sizeof p->words[0] * size);
            if (!p) rt_fatal("vk_rec: named recording page allocation");
            p->size = size;
        }
        p->used = 0;
        p->next = NULL;
        if (tape->last) tape->last->next = p;
        else tape->first = p;
        tape->last = p;
    }
    uint64_t *dst = p->words + p->used;
    p->used += words;
    tape->words += words;
    *dst = op | words << 32;
    if (named_record_is_draw(op)) {
        tape->last_draw = dst;
        const uint64_t paired_draw = pg_current_draw();
        if (paired_draw > 0xfffffu) rt_fatal("paired tape draw ID overflow");
        *dst |= (paired_draw & 0xff) << 8 | (paired_draw >> 8) << 17;
    }
    return dst + 1;
}

static void rec_main(void *arg) {
    (void)arg;
    plat_thread_priority(rec_prio);
    uint64_t t = 0;
    int slept = 0;   // the last thing it did was sleep: nothing new then means still idle, so no spin before the next sleep
    for (;;) {
        uint64_t h = __atomic_load_n(&head, __ATOMIC_ACQUIRE);
        if (t == h) {
            for (int i = 0; !slept && i < 4096 && t == h; i++) _mm_pause(), h = __atomic_load_n(&head, __ATOMIC_ACQUIRE);
            if (t == h) {
                __atomic_store_n(&sleeping, 1, __ATOMIC_SEQ_CST);
                h = __atomic_load_n(&head, __ATOMIC_SEQ_CST);
                if (t == h) plat_event_wait_ns(&wake_ev, 2000000);   // a missed wake costs at most 2 ms
                __atomic_store_n(&sleeping, 0, __ATOMIC_RELAXED);
                slept = 1;
                continue;
            }
        }
        slept = 0;
        // NX2NAVI_REC_DELAY_US (debug): the recorder falls this far behind each batch it finds, as on a slow machine,
        // so objects the replay lets go of meet packets it has not made yet (NX2NAVI_REC_CHECK).
        if (rec_delay_ns) plat_sleep_ns(rec_delay_ns);
        for (int k = 0; t != h; k++) {
            uint64_t w = ring[t % RING_WORDS];
            uint32_t op = (uint32_t)(w & 0xffff), n = (uint32_t)(w >> 32);
            if (op != R_PAD) exec_packet(rec_cb, op, &ring[t % RING_WORDS + 1]);
            t += n;
            if ((k & 63) == 63) __atomic_store_n(&tail, t, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&tail, t, __ATOMIC_RELEASE);
    }
    return;
}

// ---- producer

// Wakes the recorder when it sleeps or is about to: whoever takes the flag back sets the event, once per sleep. Setting
// the event for a recorder that has not reached its wait yet makes that wait return at once.
static void wake_if_sleeping(void) {
    if (__atomic_load_n(&sleeping, __ATOMIC_RELAXED) && __atomic_exchange_n(&sleeping, 0, __ATOMIC_SEQ_CST))
        plat_event_set(&wake_ev);
}

static void wake(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    wake_if_sleeping();
}

static void publish_now(void) {
    if (published_h == put_h) return;
    published_h = put_h, unpublished_packets = 0;
    RS_.publications++;
    __atomic_store_n(&head, put_h, __ATOMIC_RELEASE);
    wake_if_sleeping();
}

static void wait_space(uint64_t need) {
    if (put_h + need - tail_seen <= RING_WORDS) return;   // room even by the older tail
    tail_seen = __atomic_load_n(&tail, __ATOMIC_ACQUIRE);
    if (put_h + need - tail_seen <= RING_WORDS) return;
    RP_SCOPE(rp_ring_wait, RP_RING_SPACE);
    RP_VALUE(RPK_WORK_UNIT, gfx_rwt_current_id());
    RWT_STAGE(work_ring_wait, RWT_STAGE_RING_WAIT);
    RS_.full_waits++;
    uint64_t t0 = now_ns();
    publish_now();
    wake();
    while (put_h + need - (tail_seen = __atomic_load_n(&tail, __ATOMIC_ACQUIRE)) > RING_WORDS) _mm_pause();
    full_ns_all += now_ns() - t0;
}

// Room for a packet of bytes of arguments; the caller fills it and calls pub().
static void *put(uint32_t op, size_t bytes) {
    uint64_t n = 1 + (bytes + 7) / 8, pos = put_h % RING_WORDS;
    if (n > RING_WORDS / 4) rt_fatal("vk_rec: a packet of %llu bytes", (unsigned long long)bytes);
    if (named_tape) return named_record_put(named_tape, op, n);
    if (pos + n > RING_WORDS) {
        uint64_t pad = RING_WORDS - pos;
        wait_space(pad);
        ring[pos] = (uint64_t)R_PAD | pad << 32;
        put_h += pad, pos = 0;
    }
    wait_space(n);
    ring[pos] = (uint64_t)op | n << 32;
    // Packers reserve room for optional arrays they may leave unwritten (BeginRendering's depth and stencil); with
    // NX2NAVI_REC_CHECK those words would still hold handles from the ring's previous lap.
    if (rec_chk) memset(&ring[pos + 1], 0, (n - 1) * 8);
    put_h += n;
    RS_.packets++, RS_.words += n;
    return &ring[pos + 1];
}

static void pub(void) {
    if (named_tape) return;
    unpublished_packets++;
    if (!batch_depth || unpublished_packets >= BATCH_PACKETS || put_h - published_h >= BATCH_WORDS) publish_now();
    else RS_.publication_deferrals++;
}

int rec_batch_begin(VkCommandBuffer cb) {
    // Worker command buffers execute their Vulkan calls directly. Checking keeps per-packet publication so its
    // existing ring scanner does not conceal handles held in an unpublished batch.
    if (!rec_live || cb != rec_cb || rec_chk) return 0;
    batch_depth++;
    return 1;
}

void rec_batch_end(int entered) {
    if (!entered) return;
    if (!batch_depth) rt_fatal("vk_rec: unbalanced operation batch");
    if (!--batch_depth) publish_now();
}

void rec_drain(void) {
    if (named_tape && named_tape->first) named_record_flush_on_owner();
    if (!rec_thread || __atomic_load_n(&tail, __ATOMIC_ACQUIRE) == put_h) return;
    RP_SCOPE(rp_rec_drain, RP_REC_DRAIN);
    RP_VALUE(RPK_WORK_UNIT, gfx_rwt_current_id());
    RWT_STAGE(work_rec_drain, RWT_STAGE_DRAIN);
    uint64_t t0 = now_ns();
    publish_now();
    wake();
    for (int i = 0; __atomic_load_n(&tail, __ATOMIC_ACQUIRE) != put_h; i++)
        if (i < 20000) _mm_pause();
        else plat_yield();
    uint64_t d = now_ns() - t0;
    RS_.drains++, RS_.drain_ns += d, drain_ns_all += d;
}

void rec_wait_totals(uint64_t *full_ns, uint64_t *drain_ns) { *full_ns = full_ns_all, *drain_ns = drain_ns_all; }

void rec_begin(VkCommandBuffer cb, uint64_t fence) {
    publish_now();                     // part switches cannot strand completed packets behind a batch
    static int mode = -1;
    if (mode < 0) {
        // Default off on AMD GPUs. With the recorder those drivers lost the device or hung the GPU at startup on
        // RDNA 2, 3 and 4, under AMD's Windows driver and under RADV (issues #5, #40, #277 and #283: a black screen,
        // or VK_ERROR_DEVICE_LOST with a breadcrumb naming a part of a replay submission, and vk_recorder = 0 gets
        // past it). Keeping objects until their submission completed and ending a part from the recorder
        // (rec_end_cb) fixed the white scene on an RX 6700 XT, but not this: 0.2.8 turned the recorder on for every
        // GPU and the AMD reports came back the same day. NX2NAVI_VK_RECORDER=1 turns it on for an A/B run.
        const char *set = cfg_get("NX2NAVI_VK_RECORDER");
        mode = rt_knob("VK_RECORDER", vk_caps.amd ? "0" : "1");
        if (!mode && vk_caps.amd && !(set && *set))
            rt_log("vk_rec: no recorder thread on AMD GPUs (NX2NAVI_VK_RECORDER=1 turns it on)");
        if (mode) {
            plat_event_init(&wake_ev, 0, 0);
            rec_prio = plat_thread_priority_get();
            rec_chk = rt_knob("REC_CHECK", "0");   // debug switches, read before the recorder starts
            const char *d = cfg_get("NX2NAVI_REC_DELAY_US");
            rec_delay_ns = d && *d && atoi(d) > 0 ? (uint64_t)atoi(d) * 1000 : 0;
            rec_thread = plat_thread_new(rec_main, NULL, "vk recorder");
            if (!rec_thread) {
                rt_log("vk_rec: no recorder thread: the replay makes its Vulkan calls itself");
                mode = 0;
            } else {
                rt_log("vk_rec: the replay's Vulkan commands are made by a recorder thread%s",
                       mode == 2 ? " in the B blocks (NX2NAVI_AB)" : "");
                if (rec_chk) rt_log("vk_rec: NX2NAVI_REC_CHECK: deferred and destroyed objects are searched in the ring");
                if (rec_delay_ns) rt_log("vk_rec: NX2NAVI_REC_DELAY_US: the recorder waits %llu us before each batch",
                                         (unsigned long long)(rec_delay_ns / 1000));
            }
        }
    }
    RS_.parts++;
    if (!RT_KNOB_ON(mode)) return;
    RS_.parts_on++;
    rec_cb = cb;   // the recorder is idle: rec_end drained it
    __atomic_store_n(&part_h0, put_h, __ATOMIC_RELEASE);
    __atomic_store_n(&part_fence, fence, __ATOMIC_RELEASE);
    rec_live = 1;
}

void rec_end(void) {
    if (!rec_live) return;
    rec_drain();
    rec_live = 0;
}

// NX2NAVI_REC_END (default 1): the thread that recorded the part also ends it, after the breadcrumb crumb (kind 0: none)
// that vk_sync.c writes at the end of a submission. On an RX 6700 XT (driver 26.10.1, issue #5) parts the recorder
// recorded and the submitting thread ended broke when a submission was split (vk_sync.c vk_sync_split): the GPU hung
// or the scene turned green, then white. The handoff in rec_drain orders the two threads, so Vulkan allows the old
// split; the driver did not cope with it. NX2NAVI_REC_END=0 brings the old split back.
// The line is written only when a part was recorded by the recorder: with the recorder off (the default on AMD) the
// switch changes nothing, and reports read an unconditional line as proof that the recorder was running (#315).
typedef struct { int kind; uint64_t n; } A_EndCb;
int rec_end_cb(VkCommandBuffer cb, int crumb, uint64_t n) {
    static int mode = -1, said;
    if (mode < 0) mode = rt_knob("REC_END", "1");
    if (rec_live && cb == rec_cb && !said) {
        said = 1;
        rt_log("vk_rec: a part the recorder records is ended by %s (NX2NAVI_REC_END=%d)",
               mode ? "the recorder" : "the submitting thread", mode);
    }
    if (!rec_live || cb != rec_cb || !mode) {
        rec_end();
        if (crumb) vk_crumb(cb, crumb, n);
        return 0;
    }
    A_EndCb *a = put(R_EndCb, sizeof *a);
    *a = (A_EndCb){crumb, n};
    pub();
    rec_drain();
    rec_live = 0;
    return 1;
}

void rec_stats_log(void) {
    if (!(rt_trace & RT_TRACE_PERF) || !RS_.parts) return;
    rt_log("vk_rec: %llu of %llu parts recorded by the recorder: %llu packets (%.1f MiB), %llu drains (%llu for a call "
           "without a packet) waited %.2f ms in all, ring full %llu times",
           (unsigned long long)RS_.parts_on, (unsigned long long)RS_.parts, (unsigned long long)RS_.packets,
           RS_.words * 8 / 1048576.0, (unsigned long long)RS_.drains, (unsigned long long)RS_.fallbacks,
           RS_.drain_ns / 1e6, (unsigned long long)RS_.full_waits);
    rt_log("vk_rec: coverage: retained pushes %llu bytes %llu publication deferrals %llu publications %llu",
           (unsigned long long)RS_.retained_pushes, (unsigned long long)RS_.retained_bytes,
           (unsigned long long)RS_.publication_deferrals, (unsigned long long)RS_.publications);
    memset(&RS_, 0, sizeof RS_);
}

// NX2NAVI_REC_CHECK=1 (debug, recorder on): the packets of the part being recorded are searched word by word for an object
// vk_memory.c lets go of. put() zeroes each packet's room, so only words a packer wrote can match. A hit is a hazard
// - at a deferral (destroy 0) when the stamp tl is below the part's value: vk_memory.c collect_locked may destroy the
//   object once the GPU reaches tl, before the part ran and, with the recorder behind, before it made the call;
// - at a destruction (destroy 1) always: a packet not made yet hands the driver a dead handle, a made one leaves it
//   in a command buffer not yet submitted.
// "Made" means before the tail the recorder published, which trails it by up to 64 packets. Hazards are logged (the
// first 64) and counted by kind, packet and case for rec_check_log; named deferrals that wait long enough are only
// counted. Reads race the producer only in words below head, which stay put until the ring
// wraps (16 MiB later).
static const char *const kind_name[REC_KINDS] = {"image", "view", "buffer"};
static volatile int32_t chk_seen[2], chk_named, chk_logged, chk_hz[2][2][REC_KINDS][64];   // [destroy][made][kind][op]
void rec_check_handle(int kind, uint64_t handle, int destroy, uint64_t tl, uint64_t gpu) {
    if (!rec_chk || !handle || kind < 0 || kind >= REC_KINDS || !__atomic_load_n(&rec_live, __ATOMIC_RELAXED)) return;
    uint64_t h = __atomic_load_n(&head, __ATOMIC_ACQUIRE), p = __atomic_load_n(&part_h0, __ATOMIC_ACQUIRE);
    uint64_t fence = __atomic_load_n(&part_fence, __ATOMIC_ACQUIRE);
    if (p > h || h - p > RING_WORDS / 2) return;   // a part this large is not searched
    plat_inc32(&chk_seen[destroy != 0]);
    while (p < h) {
        uint64_t w = ring[p % RING_WORDS];
        uint32_t op = (uint32_t)(w & 0xffff), n = (uint32_t)(w >> 32);
        if (!n) return;   // overwritten meanwhile
        if (op != R_PAD)
            for (uint32_t i = 1; i < n; i++) {
                if (ring[(p + i) % RING_WORDS] != handle) continue;
                int made = p < __atomic_load_n(&tail, __ATOMIC_ACQUIRE);
                if (!destroy && tl >= fence) { plat_inc32(&chk_named); return; }
                plat_inc32(&chk_hz[destroy][made][kind][op & 63]);
                if (plat_inc32(&chk_logged) <= 64)
                    rt_log("vk_rec: check: HAZARD: %s %#llx %s while packet op %u (byte %u of its arguments) of the "
                           "part being recorded names it, %s; deferral stamp %llu, part value %llu, GPU at %llu",
                           kind_name[kind], (unsigned long long)handle, destroy ? "destroyed" : "deferred", op,
                           8 * (i - 1), made ? "made" : "not known made", (unsigned long long)tl,
                           (unsigned long long)fence, (unsigned long long)gpu);
                return;
            }
        p += n;
    }
}

void rec_check_log(void) {
    static volatile int32_t said;
    if (!rec_chk || plat_xchg32(&said, 1)) return;
    int any = 0;
    for (int d = 0; d < 2; d++)
        for (int m = 0; m < 2; m++)
            for (int k = 0; k < REC_KINDS; k++)
                for (int op = 0; op < 64; op++)
                    if (chk_hz[d][m][k][op]) {
                        any = 1;
                        rt_log("vk_rec: check summary: %d hazards: %s %s, packet op %d %s", (int)chk_hz[d][m][k][op],
                               kind_name[k], d ? "destroyed" : "deferred", op, m ? "made" : "not known made");
                    }
    rt_log("vk_rec: check summary: %s; searched for %d objects deferred and %d destroyed while a part was recorded; %d "
           "deferred ones the part named waited for its value", any ? "hazards above" : "no hazards", (int)chk_seen[0],
           (int)chk_seen[1], (int)chk_named);
}

#define OWNED(cb) (named_tape ? (cb) == named_tape->cb : rec_live && (cb) == rec_cb)
// A call the ring takes no packet for: everything queued first, then the call here.
#define FALLBACK() (RWT_COUNT(RWT_COUNT_RING_FALLBACK, 1), rec_drain(), RS_.fallbacks++)

// Copies n elements of arr after the fixed part at *at and returns where they went (NULL for none).
static void *tail_copy(uint8_t **at, const void *arr, size_t bytes) {
    if (!arr || !bytes) return NULL;
    void *d = *at;
    memcpy(d, arr, bytes);
    *at += (bytes + 7) & ~(size_t)7;
    return d;
}
#define A8(x) (((x) + 7) & ~(size_t)7)

// ---- fixed-size commands: the arguments after cb, as a struct

#define FIXED(name, params, call_args, ...)                                                                             \
    typedef struct { __VA_ARGS__; } A_##name;                                                                          \
    void rc_vkCmd##name params {                                                                                       \
        const int paired_issue = named_record_is_draw(R_##name) && (!named_tape || named_tape->cb != cb) && pg_current_draw(); \
        if (paired_issue) pg_issue(1); \
        RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT); \
        if (!OWNED(cb)) { \
            const uint64_t paired_start = paired_issue ? pg_start() : 0; \
            vkCmd##name call_args; \
            pg_stop(paired_start, PG_DRAW_ISSUE); \
            return; \
        } \
        A_##name *a = put(R_##name, sizeof *a);                                                                        \
        PACK_##name;                                                                                                    \
        pub();                                                                                                          \
    }

#define PACK_BeginQuery *a = (A_BeginQuery){p, q, f}
FIXED(BeginQuery, (VkCommandBuffer cb, VkQueryPool p, uint32_t q, VkQueryControlFlags f), (cb, p, q, f),
      VkQueryPool p; uint32_t q; VkQueryControlFlags f)
#define PACK_BindIndexBuffer *a = (A_BindIndexBuffer){b, o, t}
FIXED(BindIndexBuffer, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t), (cb, b, o, t), VkBuffer b;
      VkDeviceSize o; VkIndexType t)
#define PACK_BindPipeline *a = (A_BindPipeline){bp, p}
FIXED(BindPipeline, (VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p), (cb, bp, p), VkPipelineBindPoint bp;
      VkPipeline p)
#define PACK_Dispatch *a = (A_Dispatch){x, y, z}
FIXED(Dispatch, (VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z), (cb, x, y, z), uint32_t x, y, z)
#define PACK_DispatchIndirect *a = (A_DispatchIndirect){b, o}
FIXED(DispatchIndirect, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o), (cb, b, o), VkBuffer b; VkDeviceSize o)
#define PACK_Draw *a = (A_Draw){n, i, f, fi}
FIXED(Draw, (VkCommandBuffer cb, uint32_t n, uint32_t i, uint32_t f, uint32_t fi), (cb, n, i, f, fi), uint32_t n, i, f, fi)
#define PACK_DrawIndexed *a = (A_DrawIndexed){n, i, f, v, fi}
FIXED(DrawIndexed, (VkCommandBuffer cb, uint32_t n, uint32_t i, uint32_t f, int32_t v, uint32_t fi), (cb, n, i, f, v, fi),
      uint32_t n, i, f; int32_t v; uint32_t fi)
#define PACK_DrawIndexedIndirect *a = (A_DrawIndexedIndirect){b, o, n, s}
FIXED(DrawIndexedIndirect, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s), (cb, b, o, n, s),
      VkBuffer b; VkDeviceSize o; uint32_t n, s)
#define PACK_DrawIndirect *a = (A_DrawIndirect){b, o, n, s}
FIXED(DrawIndirect, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s), (cb, b, o, n, s),
      VkBuffer b; VkDeviceSize o; uint32_t n, s)
#define PACK_EndQuery *a = (A_EndQuery){p, q}
FIXED(EndQuery, (VkCommandBuffer cb, VkQueryPool p, uint32_t q), (cb, p, q), VkQueryPool p; uint32_t q)
#define PACK_EndRendering (void)a
FIXED(EndRendering, (VkCommandBuffer cb), (cb), int unused)
#define PACK_FillBuffer *a = (A_FillBuffer){b, o, n, v}
FIXED(FillBuffer, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize n, uint32_t v), (cb, b, o, n, v),
      VkBuffer b; VkDeviceSize o, n; uint32_t v)
#define PACK_ResetQueryPool *a = (A_ResetQueryPool){p, f, n}
FIXED(ResetQueryPool, (VkCommandBuffer cb, VkQueryPool p, uint32_t f, uint32_t n), (cb, p, f, n), VkQueryPool p;
      uint32_t f, n)
#define PACK_SetBlendConstants memcpy(a->c, c, sizeof a->c)
FIXED(SetBlendConstants, (VkCommandBuffer cb, const float c[4]), (cb, c), float c[4])
#define PACK_SetCullMode a->v = m
FIXED(SetCullMode, (VkCommandBuffer cb, VkCullModeFlags m), (cb, m), VkCullModeFlags v)
#define PACK_SetDepthBias *a = (A_SetDepthBias){c, cl, s}
FIXED(SetDepthBias, (VkCommandBuffer cb, float c, float cl, float s), (cb, c, cl, s), float c, cl, s)
#define PACK_SetDepthBiasEnable a->v = v
FIXED(SetDepthBiasEnable, (VkCommandBuffer cb, VkBool32 v), (cb, v), VkBool32 v)
#define PACK_SetDepthCompareOp a->v = v
FIXED(SetDepthCompareOp, (VkCommandBuffer cb, VkCompareOp v), (cb, v), VkCompareOp v)
#define PACK_SetDepthTestEnable a->v = v
FIXED(SetDepthTestEnable, (VkCommandBuffer cb, VkBool32 v), (cb, v), VkBool32 v)
#define PACK_SetDepthWriteEnable a->v = v
FIXED(SetDepthWriteEnable, (VkCommandBuffer cb, VkBool32 v), (cb, v), VkBool32 v)
#define PACK_SetFrontFace a->v = v
FIXED(SetFrontFace, (VkCommandBuffer cb, VkFrontFace v), (cb, v), VkFrontFace v)
#define PACK_SetPrimitiveRestartEnable a->v = v
FIXED(SetPrimitiveRestartEnable, (VkCommandBuffer cb, VkBool32 v), (cb, v), VkBool32 v)
#define PACK_SetPrimitiveTopology a->v = v
FIXED(SetPrimitiveTopology, (VkCommandBuffer cb, VkPrimitiveTopology v), (cb, v), VkPrimitiveTopology v)
#define PACK_SetRasterizerDiscardEnable a->v = v
FIXED(SetRasterizerDiscardEnable, (VkCommandBuffer cb, VkBool32 v), (cb, v), VkBool32 v)
#define PACK_SetStencilCompareMask *a = (A_SetStencilCompareMask){f, v}
FIXED(SetStencilCompareMask, (VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t v), (cb, f, v), VkStencilFaceFlags f;
      uint32_t v)
#define PACK_SetStencilOp *a = (A_SetStencilOp){f, x, y, z, d}
FIXED(SetStencilOp, (VkCommandBuffer cb, VkStencilFaceFlags f, VkStencilOp x, VkStencilOp y, VkStencilOp z, VkCompareOp d),
      (cb, f, x, y, z, d), VkStencilFaceFlags f; VkStencilOp x, y, z; VkCompareOp d)
#define PACK_SetStencilReference *a = (A_SetStencilReference){f, v}
FIXED(SetStencilReference, (VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t v), (cb, f, v), VkStencilFaceFlags f;
      uint32_t v)
#define PACK_SetStencilTestEnable a->v = v
FIXED(SetStencilTestEnable, (VkCommandBuffer cb, VkBool32 v), (cb, v), VkBool32 v)
#define PACK_SetStencilWriteMask *a = (A_SetStencilWriteMask){f, v}
FIXED(SetStencilWriteMask, (VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t v), (cb, f, v), VkStencilFaceFlags f;
      uint32_t v)
#define PACK_WriteTimestamp *a = (A_WriteTimestamp){s, p, q}
FIXED(WriteTimestamp, (VkCommandBuffer cb, VkPipelineStageFlagBits s, VkQueryPool p, uint32_t q), (cb, s, p, q),
      VkPipelineStageFlagBits s; VkQueryPool p; uint32_t q)
#define PACK_WriteTimestamp2 *a = (A_WriteTimestamp2){s, p, q}
FIXED(WriteTimestamp2, (VkCommandBuffer cb, VkPipelineStageFlags2 s, VkQueryPool p, uint32_t q), (cb, s, p, q),
      VkPipelineStageFlags2 s; VkQueryPool p; uint32_t q)

// ---- commands with arrays: a struct with the call's arguments, the arrays after it, pointers into the packet

typedef struct { uint32_t n; const VkViewport *v; } A_SetViewportWithCount;
void rc_vkCmdSetViewportWithCount(VkCommandBuffer cb, uint32_t n, const VkViewport *v) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { vkCmdSetViewportWithCount(cb, n, v); return; }
    A_SetViewportWithCount *a = put(R_SetViewportWithCount, sizeof *a + sizeof *v * n);
    uint8_t *at = (uint8_t *)(a + 1);
    a->n = n, a->v = tail_copy(&at, v, sizeof *v * n);
    pub();
}

typedef struct { uint32_t n; const VkRect2D *r; } A_SetScissorWithCount;
void rc_vkCmdSetScissorWithCount(VkCommandBuffer cb, uint32_t n, const VkRect2D *r) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { vkCmdSetScissorWithCount(cb, n, r); return; }
    A_SetScissorWithCount *a = put(R_SetScissorWithCount, sizeof *a + sizeof *r * n);
    uint8_t *at = (uint8_t *)(a + 1);
    a->n = n, a->r = tail_copy(&at, r, sizeof *r * n);
    pub();
}

typedef struct {
    VkPipelineBindPoint bp;
    VkPipelineLayout l;
    uint32_t first, n, nd;
    const VkDescriptorSet *s;
    const uint32_t *d;
} A_BindDescriptorSets;
void rc_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first,
                                uint32_t n, const VkDescriptorSet *s, uint32_t nd, const uint32_t *d) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { vkCmdBindDescriptorSets(cb, bp, l, first, n, s, nd, d); return; }
    A_BindDescriptorSets *a = put(R_BindDescriptorSets, sizeof *a + A8(sizeof *s * n) + A8(sizeof *d * nd));
    uint8_t *at = (uint8_t *)(a + 1);
    *a = (A_BindDescriptorSets){bp, l, first, n, nd, NULL, NULL};
    a->s = tail_copy(&at, s, sizeof *s * n), a->d = tail_copy(&at, d, sizeof *d * nd);
    pub();
}

typedef struct { uint32_t first, n; const VkBuffer *b; const VkDeviceSize *o, *sz, *st; } A_BindVertexBuffers2;
void rc_vkCmdBindVertexBuffers2(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o,
                                const VkDeviceSize *sz, const VkDeviceSize *st) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { vkCmdBindVertexBuffers2(cb, first, n, b, o, sz, st); return; }
    size_t e = sizeof(VkDeviceSize) * n;
    A_BindVertexBuffers2 *a = put(R_BindVertexBuffers2, sizeof *a + A8(sizeof *b * n) + 3 * A8(e));
    uint8_t *at = (uint8_t *)(a + 1);
    a->first = first, a->n = n;
    a->b = tail_copy(&at, b, sizeof *b * n), a->o = tail_copy(&at, o, e);
    a->sz = sz ? tail_copy(&at, sz, e) : NULL, a->st = st ? tail_copy(&at, st, e) : NULL;
    pub();
}

typedef struct { VkImage s; VkImageLayout sl; VkImage d; VkImageLayout dl; uint32_t n; const void *r; VkFilter f; } A_Img;
#define IMG_CMD(name, rtype, params, call, ...)                                                                         \
    void rc_vkCmd##name params {                                                                                       \
        RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT); \
        if (!OWNED(cb)) { vkCmd##name call; return; }                                                                  \
        A_Img *a = put(R_##name, sizeof *a + sizeof(rtype) * n);                                                       \
        uint8_t *at = (uint8_t *)(a + 1);                                                                              \
        *a = (A_Img){__VA_ARGS__};                                                                                      \
        a->r = tail_copy(&at, r, sizeof(rtype) * n);                                                                   \
        pub();                                                                                                          \
    }
IMG_CMD(BlitImage, VkImageBlit, (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n,
        const VkImageBlit *r, VkFilter f), (cb, s, sl, d, dl, n, r, f), s, sl, d, dl, n, NULL, f)
IMG_CMD(CopyImage, VkImageCopy, (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n,
        const VkImageCopy *r), (cb, s, sl, d, dl, n, r), s, sl, d, dl, n, NULL, 0)
IMG_CMD(ResolveImage, VkImageResolve, (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl,
        uint32_t n, const VkImageResolve *r), (cb, s, sl, d, dl, n, r), s, sl, d, dl, n, NULL, 0)

typedef struct { uint64_t s, d; VkImageLayout l; uint32_t n; const void *r; } A_Xfer;   // buffer or image handles
#define XFER_CMD(name, rtype, params, call, S, D, L)                                                                    \
    void rc_vkCmd##name params {                                                                                       \
        RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT); \
        if (!OWNED(cb)) { vkCmd##name call; return; }                                                                  \
        A_Xfer *a = put(R_##name, sizeof *a + sizeof(rtype) * n);                                                      \
        uint8_t *at = (uint8_t *)(a + 1);                                                                              \
        *a = (A_Xfer){(uint64_t)(S), (uint64_t)(D), L, n, NULL};                                                        \
        a->r = tail_copy(&at, r, sizeof(rtype) * n);                                                                   \
        pub();                                                                                                          \
    }
XFER_CMD(CopyBuffer, VkBufferCopy, (VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *r),
         (cb, s, d, n, r), s, d, 0)
XFER_CMD(CopyBufferToImage, VkBufferImageCopy, (VkCommandBuffer cb, VkBuffer s, VkImage d, VkImageLayout dl, uint32_t n,
         const VkBufferImageCopy *r), (cb, s, d, dl, n, r), s, d, dl)
XFER_CMD(CopyImageToBuffer, VkBufferImageCopy, (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkBuffer d, uint32_t n,
         const VkBufferImageCopy *r), (cb, s, sl, d, n, r), s, d, sl)

typedef struct { uint32_t na, nr; const VkClearAttachment *a; const VkClearRect *r; } A_ClearAttachments;
void rc_vkCmdClearAttachments(VkCommandBuffer cb, uint32_t na, const VkClearAttachment *ca, uint32_t nr, const VkClearRect *r) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { vkCmdClearAttachments(cb, na, ca, nr, r); return; }
    A_ClearAttachments *a = put(R_ClearAttachments, sizeof *a + A8(sizeof *ca * na) + A8(sizeof *r * nr));
    uint8_t *at = (uint8_t *)(a + 1);
    a->na = na, a->nr = nr;
    a->a = tail_copy(&at, ca, sizeof *ca * na), a->r = tail_copy(&at, r, sizeof *r * nr);
    pub();
}

typedef struct { VkImage i; VkImageLayout l; union { VkClearColorValue c; VkClearDepthStencilValue ds; } v; uint32_t n;
                 const VkImageSubresourceRange *r; } A_ClearImage;
void rc_vkCmdClearColorImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue *c, uint32_t n,
                             const VkImageSubresourceRange *r) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { vkCmdClearColorImage(cb, i, l, c, n, r); return; }
    A_ClearImage *a = put(R_ClearColorImage, sizeof *a + sizeof *r * n);
    uint8_t *at = (uint8_t *)(a + 1);
    a->i = i, a->l = l, a->v.c = *c, a->n = n, a->r = tail_copy(&at, r, sizeof *r * n);
    pub();
}
void rc_vkCmdClearDepthStencilImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearDepthStencilValue *c,
                                    uint32_t n, const VkImageSubresourceRange *r) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { vkCmdClearDepthStencilImage(cb, i, l, c, n, r); return; }
    A_ClearImage *a = put(R_ClearDepthStencilImage, sizeof *a + sizeof *r * n);
    uint8_t *at = (uint8_t *)(a + 1);
    a->i = i, a->l = l, a->v.ds = *c, a->n = n, a->r = tail_copy(&at, r, sizeof *r * n);
    pub();
}

typedef struct { uint32_t n; const VkCommandBuffer *c; } A_ExecuteCommands;
void rc_vkCmdExecuteCommands(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer *c) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { vkCmdExecuteCommands(cb, n, c); return; }
    A_ExecuteCommands *a = put(R_ExecuteCommands, sizeof *a + sizeof *c * n);
    uint8_t *at = (uint8_t *)(a + 1);
    a->n = n, a->c = tail_copy(&at, c, sizeof *c * n);
    pub();
}

typedef struct { VkPipelineLayout l; VkShaderStageFlags st; uint32_t o, n; const void *v; } A_PushConstants;
void rc_vkCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t o, uint32_t n,
                           const void *v) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { vkCmdPushConstants(cb, l, st, o, n, v); return; }
    A_PushConstants *a = put(R_PushConstants, sizeof *a + n);
    uint8_t *at = (uint8_t *)(a + 1);
    *a = (A_PushConstants){l, st, o, n, NULL};
    a->v = tail_copy(&at, v, n);
    pub();
}

void rc_vkCmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *di) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { vkCmdPipelineBarrier2(cb, di); return; }
    int chained = di->pNext != NULL;
    for (uint32_t i = 0; i < di->memoryBarrierCount; i++) chained |= di->pMemoryBarriers[i].pNext != NULL;
    for (uint32_t i = 0; i < di->bufferMemoryBarrierCount; i++) chained |= di->pBufferMemoryBarriers[i].pNext != NULL;
    for (uint32_t i = 0; i < di->imageMemoryBarrierCount; i++) chained |= di->pImageMemoryBarriers[i].pNext != NULL;
    if (chained) { FALLBACK(); vkCmdPipelineBarrier2(cb, di); return; }
    size_t m = sizeof *di->pMemoryBarriers * di->memoryBarrierCount;
    size_t b = sizeof *di->pBufferMemoryBarriers * di->bufferMemoryBarrierCount;
    size_t im = sizeof *di->pImageMemoryBarriers * di->imageMemoryBarrierCount;
    VkDependencyInfo *a = put(R_PipelineBarrier2, sizeof *a + A8(m) + A8(b) + A8(im));
    uint8_t *at = (uint8_t *)(a + 1);
    *a = *di;
    a->pMemoryBarriers = tail_copy(&at, di->pMemoryBarriers, m);
    a->pBufferMemoryBarriers = tail_copy(&at, di->pBufferMemoryBarriers, b);
    a->pImageMemoryBarriers = tail_copy(&at, di->pImageMemoryBarriers, im);
    pub();
}

void rc_vkCmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { vkCmdBeginRendering(cb, ri); return; }
    int chained = ri->pNext != NULL || (ri->pDepthAttachment && ri->pDepthAttachment->pNext) ||
                  (ri->pStencilAttachment && ri->pStencilAttachment->pNext);
    for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) chained |= ri->pColorAttachments[i].pNext != NULL;
    if (chained) { FALLBACK(); vkCmdBeginRendering(cb, ri); return; }
    size_t c = sizeof *ri->pColorAttachments * ri->colorAttachmentCount, one = sizeof(VkRenderingAttachmentInfo);
    VkRenderingInfo *a = put(R_BeginRendering, sizeof *a + A8(c) + 2 * A8(one));
    uint8_t *at = (uint8_t *)(a + 1);
    *a = *ri;
    a->pColorAttachments = tail_copy(&at, ri->pColorAttachments, c);
    a->pDepthAttachment = ri->pDepthAttachment ? tail_copy(&at, ri->pDepthAttachment, one) : NULL;
    a->pStencilAttachment = ri->pStencilAttachment ? tail_copy(&at, ri->pStencilAttachment, one) : NULL;
    pub();
}

// ---- extension commands through function pointers

typedef struct { PFN_vkCmdPushDescriptorSetWithTemplateKHR fn; VkDescriptorUpdateTemplate tpl; VkPipelineLayout l;
                 uint32_t set; const void *data; } A_PushTpl;
void rec_push_tpl(PFN_vkCmdPushDescriptorSetWithTemplateKHR fn, VkCommandBuffer cb, VkDescriptorUpdateTemplate tpl,
                  VkPipelineLayout layout, uint32_t set, const void *data, uint32_t bytes) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { fn(cb, tpl, layout, set, data); return; }
    A_PushTpl *a = put(R_PushTpl, sizeof *a + bytes);
    uint8_t *at = (uint8_t *)(a + 1);
    *a = (A_PushTpl){fn, tpl, layout, set, NULL};
    a->data = tail_copy(&at, data, bytes);
    pub();
}

void rec_push_tpl_retained(PFN_vkCmdPushDescriptorSetWithTemplateKHR fn, VkCommandBuffer cb,
                           VkDescriptorUpdateTemplate tpl, VkPipelineLayout layout, uint32_t set,
                           const void *data, uint32_t bytes) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { fn(cb, tpl, layout, set, data); return; }
    // Keep diagnostic visibility: the lifetime checker scans inline words, not arbitrary external pointers.
    if (rec_chk) { rec_push_tpl(fn, cb, tpl, layout, set, data, bytes); return; }
    A_PushTpl *a = put(R_PushTpl, sizeof *a);
    *a = (A_PushTpl){fn, tpl, layout, set, data};
    RS_.retained_pushes++, RS_.retained_bytes += bytes;
    pub();
}

typedef struct { PFN_vkCmdPushDescriptorSetKHR fn; VkPipelineBindPoint bp; VkPipelineLayout l; uint32_t set, n;
                 VkWriteDescriptorSet *w; } A_Push;
void rec_push(PFN_vkCmdPushDescriptorSetKHR fn, VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout,
              uint32_t set, uint32_t n, const VkWriteDescriptorSet *w) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { fn(cb, bp, layout, set, n, w); return; }
    size_t bytes = A8(sizeof *w * n);
    int chained = 0;
    for (uint32_t i = 0; i < n; i++) {
        chained |= w[i].pNext != NULL;
        if (w[i].pBufferInfo) bytes += A8(sizeof *w[i].pBufferInfo * w[i].descriptorCount);
        if (w[i].pImageInfo) bytes += A8(sizeof *w[i].pImageInfo * w[i].descriptorCount);
        if (w[i].pTexelBufferView) bytes += A8(sizeof *w[i].pTexelBufferView * w[i].descriptorCount);
    }
    if (chained) { FALLBACK(); fn(cb, bp, layout, set, n, w); return; }
    A_Push *a = put(R_Push, sizeof *a + bytes);
    uint8_t *at = (uint8_t *)(a + 1);
    *a = (A_Push){fn, bp, layout, set, n, NULL};
    a->w = tail_copy(&at, w, sizeof *w * n);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = w[i].descriptorCount;
        a->w[i].pBufferInfo = tail_copy(&at, w[i].pBufferInfo, w[i].pBufferInfo ? sizeof *w[i].pBufferInfo * k : 0);
        a->w[i].pImageInfo = tail_copy(&at, w[i].pImageInfo, w[i].pImageInfo ? sizeof *w[i].pImageInfo * k : 0);
        a->w[i].pTexelBufferView =
            tail_copy(&at, w[i].pTexelBufferView, w[i].pTexelBufferView ? sizeof *w[i].pTexelBufferView * k : 0);
    }
    pub();
}

typedef struct { PFN_vkCmdSetVertexInputEXT fn; uint32_t nb, na; const VkVertexInputBindingDescription2EXT *b;
                 const VkVertexInputAttributeDescription2EXT *v; } A_VertexInput;
void rec_vertex_input(PFN_vkCmdSetVertexInputEXT fn, VkCommandBuffer cb, uint32_t nb,
                      const VkVertexInputBindingDescription2EXT *b, uint32_t na,
                      const VkVertexInputAttributeDescription2EXT *v) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { fn(cb, nb, b, na, v); return; }
    A_VertexInput *a = put(R_VertexInput, sizeof *a + A8(sizeof *b * nb) + A8(sizeof *v * na));
    uint8_t *at = (uint8_t *)(a + 1);
    *a = (A_VertexInput){fn, nb, na, NULL, NULL};
    a->b = tail_copy(&at, b, sizeof *b * nb), a->v = tail_copy(&at, v, sizeof *v * na);   // pNext: always NULL there
    pub();
}

typedef struct { PFN_vkCmdSetDepthClampEnableEXT fn; VkBool32 v; } A_Bool;
void rec_bool(PFN_vkCmdSetDepthClampEnableEXT fn, VkCommandBuffer cb, VkBool32 v) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { fn(cb, v); return; }
    A_Bool *a = put(R_Bool, sizeof *a);
    *a = (A_Bool){fn, v};
    pub();
}

typedef struct { PFN_vkCmdSetPolygonModeEXT fn; VkPolygonMode m; } A_PolygonMode;
void rec_polygon_mode(PFN_vkCmdSetPolygonModeEXT fn, VkCommandBuffer cb, VkPolygonMode m) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { fn(cb, m); return; }
    A_PolygonMode *a = put(R_PolygonMode, sizeof *a);
    *a = (A_PolygonMode){fn, m};
    pub();
}

typedef struct { PFN_vkCmdDrawMeshTasksEXT fn; uint32_t x, y, z; } A_DrawMesh;
void rec_draw_mesh(PFN_vkCmdDrawMeshTasksEXT fn, VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    if (!named_tape || named_tape->cb != cb) pg_issue(1);
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) {
        const uint64_t paired_start = pg_current_draw() ? pg_start() : 0;
        fn(cb, x, y, z);
        pg_stop(paired_start, PG_DRAW_ISSUE);
        return;
    }
    A_DrawMesh *a = put(R_DrawMesh, sizeof *a);
    *a = (A_DrawMesh){fn, x, y, z};
    pub();
}

typedef struct { PFN_vkCmdDrawMeshTasksIndirectEXT fn; VkBuffer b; VkDeviceSize o; uint32_t n, stride; } A_DrawMeshInd;
void rec_draw_mesh_ind(PFN_vkCmdDrawMeshTasksIndirectEXT fn, VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n,
                       uint32_t stride) {
    if (!named_tape || named_tape->cb != cb) pg_issue(1);
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) {
        const uint64_t paired_start = pg_current_draw() ? pg_start() : 0;
        fn(cb, b, o, n, stride);
        pg_stop(paired_start, PG_DRAW_ISSUE);
        return;
    }
    A_DrawMeshInd *a = put(R_DrawMeshInd, sizeof *a);
    *a = (A_DrawMeshInd){fn, b, o, n, stride};
    pub();
}

typedef struct { PFN_vkCmdSetFragmentShadingRateKHR fn; uint32_t size; } A_ShadingRate;
static void shading_rate_call(PFN_vkCmdSetFragmentShadingRateKHR fn, VkCommandBuffer cb, uint32_t size) {
    VkExtent2D e = {size, size};
    VkFragmentShadingRateCombinerOpKHR ops[2] = {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR, VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR};
    fn(cb, &e, ops);
}
void rec_shading_rate(PFN_vkCmdSetFragmentShadingRateKHR fn, VkCommandBuffer cb, uint32_t size) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { shading_rate_call(fn, cb, size); return; }
    A_ShadingRate *a = put(R_ShadingRate, sizeof *a);
    *a = (A_ShadingRate){fn, size};
    pub();
}

typedef struct { uint32_t id; int end; } A_PassMark;
void rec_pass_mark(VkCommandBuffer cb, uint32_t id, int end) {
    RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT);
    if (!OWNED(cb)) { vk_pass_mark_cmd(cb, id, end); return; }
    A_PassMark *a = put(R_PassMark, sizeof *a);
    *a = (A_PassMark){id, end};
    pub();
}

typedef struct { void *fn; uint32_t first, n; const void *v; } A_Targets;
#define TARGET_CMD(fname, R, PFN, T)                                                                                    \
    void fname(PFN fn, VkCommandBuffer cb, uint32_t first, uint32_t n, const T *v) {                                    \
        RWT_STAGE(work_native, OWNED(cb) ? RWT_STAGE_PACK : RWT_STAGE_DIRECT); \
        if (!OWNED(cb)) { fn(cb, first, n, v); return; }                                                               \
        A_Targets *a = put(R, sizeof *a + sizeof *v * n);                                                              \
        uint8_t *at = (uint8_t *)(a + 1);                                                                              \
        *a = (A_Targets){(void *)fn, first, n, NULL};                                                                   \
        a->v = tail_copy(&at, v, sizeof *v * n);                                                                       \
        pub();                                                                                                          \
    }
TARGET_CMD(rec_blend_enable, R_BlendEnable, PFN_vkCmdSetColorBlendEnableEXT, VkBool32)
TARGET_CMD(rec_blend_equation, R_BlendEquation, PFN_vkCmdSetColorBlendEquationEXT, VkColorBlendEquationEXT)
TARGET_CMD(rec_write_mask, R_WriteMask, PFN_vkCmdSetColorWriteMaskEXT, VkColorComponentFlags)

// ---- the recorder's side

static void exec_packet(VkCommandBuffer cb, uint32_t op, void *p) {
    switch (op) {
#define F(name, ...) case R_##name: { A_##name *a = p; vkCmd##name(cb, __VA_ARGS__); break; }
    F(BeginQuery, a->p, a->q, a->f)
    F(BindIndexBuffer, a->b, a->o, a->t)
    F(BindPipeline, a->bp, a->p)
    F(Dispatch, a->x, a->y, a->z)
    F(DispatchIndirect, a->b, a->o)
    F(Draw, a->n, a->i, a->f, a->fi)
    F(DrawIndexed, a->n, a->i, a->f, a->v, a->fi)
    F(DrawIndexedIndirect, a->b, a->o, a->n, a->s)
    F(DrawIndirect, a->b, a->o, a->n, a->s)
    F(EndQuery, a->p, a->q)
    F(FillBuffer, a->b, a->o, a->n, a->v)
    F(ResetQueryPool, a->p, a->f, a->n)
    F(SetBlendConstants, a->c)
    F(SetCullMode, a->v)
    F(SetDepthBias, a->c, a->cl, a->s)
    F(SetDepthBiasEnable, a->v)
    F(SetDepthCompareOp, a->v)
    F(SetDepthTestEnable, a->v)
    F(SetDepthWriteEnable, a->v)
    F(SetFrontFace, a->v)
    F(SetPrimitiveRestartEnable, a->v)
    F(SetPrimitiveTopology, a->v)
    F(SetRasterizerDiscardEnable, a->v)
    F(SetStencilCompareMask, a->f, a->v)
    F(SetStencilOp, a->f, a->x, a->y, a->z, a->d)
    F(SetStencilReference, a->f, a->v)
    F(SetStencilTestEnable, a->v)
    F(SetStencilWriteMask, a->f, a->v)
    F(WriteTimestamp, a->s, a->p, a->q)
    F(WriteTimestamp2, a->s, a->p, a->q)
    F(SetViewportWithCount, a->n, a->v)
    F(SetScissorWithCount, a->n, a->r)
    F(BindDescriptorSets, a->bp, a->l, a->first, a->n, a->s, a->nd, a->d)
    F(BindVertexBuffers2, a->first, a->n, a->b, a->o, a->sz, a->st)
    F(ClearAttachments, a->na, a->a, a->nr, a->r)
    case R_ClearColorImage: { A_ClearImage *a = p; vkCmdClearColorImage(cb, a->i, a->l, &a->v.c, a->n, a->r); break; }
    case R_ClearDepthStencilImage: {
        A_ClearImage *a = p;
        vkCmdClearDepthStencilImage(cb, a->i, a->l, &a->v.ds, a->n, a->r);
        break;
    }
    F(PushConstants, a->l, a->st, a->o, a->n, a->v)
    F(ExecuteCommands, a->n, a->c)
#undef F
    case R_EndRendering: vkCmdEndRendering(cb); break;
    case R_BlitImage: { A_Img *a = p; vkCmdBlitImage(cb, a->s, a->sl, a->d, a->dl, a->n, a->r, a->f); break; }
    case R_CopyImage: { A_Img *a = p; vkCmdCopyImage(cb, a->s, a->sl, a->d, a->dl, a->n, a->r); break; }
    case R_ResolveImage: { A_Img *a = p; vkCmdResolveImage(cb, a->s, a->sl, a->d, a->dl, a->n, a->r); break; }
    case R_CopyBuffer: { A_Xfer *a = p; vkCmdCopyBuffer(cb, (VkBuffer)a->s, (VkBuffer)a->d, a->n, a->r); break; }
    case R_CopyBufferToImage: {
        A_Xfer *a = p;
        vkCmdCopyBufferToImage(cb, (VkBuffer)a->s, (VkImage)a->d, a->l, a->n, a->r);
        break;
    }
    case R_CopyImageToBuffer: {
        A_Xfer *a = p;
        vkCmdCopyImageToBuffer(cb, (VkImage)a->s, a->l, (VkBuffer)a->d, a->n, a->r);
        break;
    }
    case R_PipelineBarrier2: vkCmdPipelineBarrier2(cb, p); break;
    case R_BeginRendering: vkCmdBeginRendering(cb, p); break;
    case R_PushTpl: { A_PushTpl *a = p; a->fn(cb, a->tpl, a->l, a->set, a->data); break; }
    case R_Push: { A_Push *a = p; a->fn(cb, a->bp, a->l, a->set, a->n, a->w); break; }
    case R_VertexInput: { A_VertexInput *a = p; a->fn(cb, a->nb, a->b, a->na, a->v); break; }
    case R_Bool: { A_Bool *a = p; a->fn(cb, a->v); break; }
    case R_PolygonMode: { A_PolygonMode *a = p; a->fn(cb, a->m); break; }
    case R_BlendEnable: { A_Targets *a = p; ((PFN_vkCmdSetColorBlendEnableEXT)a->fn)(cb, a->first, a->n, a->v); break; }
    case R_BlendEquation: { A_Targets *a = p; ((PFN_vkCmdSetColorBlendEquationEXT)a->fn)(cb, a->first, a->n, a->v); break; }
    case R_WriteMask: { A_Targets *a = p; ((PFN_vkCmdSetColorWriteMaskEXT)a->fn)(cb, a->first, a->n, a->v); break; }
    case R_PassMark: { A_PassMark *a = p; vk_pass_mark_cmd(cb, a->id, a->end); break; }
    case R_DrawMesh: { A_DrawMesh *a = p; a->fn(cb, a->x, a->y, a->z); break; }
    case R_DrawMeshInd: { A_DrawMeshInd *a = p; a->fn(cb, a->b, a->o, a->n, a->stride); break; }
    case R_ShadingRate: { A_ShadingRate *a = p; shading_rate_call(a->fn, cb, a->size); break; }
    case R_EndCb: {
        A_EndCb *a = p;
        if (a->kind) vk_crumb(cb, a->kind, a->n);
        vkEndCommandBuffer(cb);
        break;
    }
    default: rt_fatal("vk_rec: unknown packet %u", op);
    }
}
