// Fixed-size in-memory capture. Close the ticket counter before reading; each
// independently committed record advertises its publication with its event kind.
#include "replay_phase_trace.h"

#define FC_CAPACITY (1u << 20)
#define FC_CLOSED (1u << 31)
typedef struct { uint64_t start, end, detail; uint32_t tid, kind; } FrameChainEvent;
_Static_assert(sizeof(FrameChainEvent) == 32, "frame chain record format");

int frame_chain_on;
static const char *frame_chain_path;
static FrameChainEvent *frame_chain_events;
static uint32_t frame_chain_next;

void frame_chain_note(unsigned kind, uint64_t start, uint64_t end, uint64_t detail, uint32_t tid) {
    uint32_t n = __atomic_load_n(&frame_chain_next, __ATOMIC_RELAXED);
    for (;;) {
        // A single extra ticket signals saturation.
        if ((n & FC_CLOSED) || n > FC_CAPACITY) return;
        if (__atomic_compare_exchange_n(&frame_chain_next, &n, n + 1, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
    }
    if (n == FC_CAPACITY) return;
    FrameChainEvent *event = &frame_chain_events[n];
    event->start = start;
    event->end = end;
    event->detail = detail;
    event->tid = tid;
    __atomic_store_n(&event->kind, kind + 1, __ATOMIC_RELEASE);
}

void frame_chain_span(unsigned kind, uint64_t start, uint64_t end, uint64_t detail) {
    if (end > start) frame_chain_note(kind, start, end, detail, plat_thread_id());
}

static void frame_chain_write(void) {
    if (!frame_chain_on) return;
    const uint32_t last = __atomic_fetch_or(&frame_chain_next, FC_CLOSED, __ATOMIC_RELAXED);
    if (last & FC_CLOSED) return;
    FILE *out = fopen(frame_chain_path, "wb");
    if (!out) {
        rt_log("frame chain: cannot open output");
        return;
    }
    const uint32_t limit = last < FC_CAPACITY ? last : FC_CAPACITY;
    uint32_t count = 0;
    fprintf(out, "NX2FC1\nlimit=%u overflow=%u\n", limit, last > FC_CAPACITY);
#define FC_NAME(name, label) fprintf(out, "%u %s\n", FC_##name, label);
    FC_KINDS(FC_NAME)
#undef FC_NAME
#define FC_NAME(name, label) fprintf(out, "%u replay/%s\n", FC_RP_BASE + RP_##name, label);
    RP_PHASES(FC_NAME)
#undef FC_NAME
    static const char *const names[] = {"game-pacing", "fence", "queue-drain", "pipeline", "translation", "texture", "astc"};
    for (unsigned k = 0; k < PERF_N; k++) fprintf(out, "%u perf/%s\n", FC_PERF_BASE + k, names[k]);
    fputc('\n', out);
    for (uint32_t i = 0; i < limit; i++) {
        const FrameChainEvent *event = &frame_chain_events[i];
        if (!__atomic_load_n(&event->kind, __ATOMIC_ACQUIRE)) continue;
        if (fwrite(event, sizeof *event, 1, out) != 1) break;
        count++;
    }
    const int failed = fclose(out);
    rt_log("frame chain: written=%u reserved=%u overflow=%u close_failed=%d", count, limit, last > FC_CAPACITY, failed != 0);
}

static void frame_chain_init(void) {
    frame_chain_path = cfg_get("NX2NAVI_FRAME_CHAIN");
    if (!frame_chain_path || !*frame_chain_path) return;
    frame_chain_events = calloc(FC_CAPACITY, sizeof *frame_chain_events);
    if (!frame_chain_events) {
        rt_log("frame chain: allocation failed");
        return;
    }
    frame_chain_on = 1;
    atexit(frame_chain_write);
    rt_log("frame chain: recording (replay scopes %s)", NX2NAVI_REPLAY_PHASES ? "enabled" : "disabled");
}
