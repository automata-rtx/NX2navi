// The recorder measures ordered replay on its owning thread. Worker CPU time can
// overlap it. Nested stage timers charge a child to its own bucket exactly once.
#include "replay_route_trace.h"

#define ROUTE_KINDS(X) \
    X(DRAW, "draw") X(MESH, "mesh") X(COMPUTE, "compute") X(TRANSFER, "transfer") \
    X(STATE_OP, "state_block") X(OTHER, "other")
#define ROUTE_KIND_ENUM(kind, label) ROUTE_OP_##kind,
enum { ROUTE_KINDS(ROUTE_KIND_ENUM) ROUTE_OP_COUNT };
#undef ROUTE_KIND_ENUM

typedef struct {
    uint64_t units, operations, samples;
    uint64_t stage_ns[ROUTE_STAGE_COUNT], stage_calls[ROUTE_STAGE_COUNT];
} ReplayRouteRow;

enum { ROUTE_STATE_BLOCK = OP_COUNT_, ROUTE_COMMAND_COUNT };

static struct {
    int enabled, phase;
    uint32_t rng;
    uint64_t wall, walk, setup, snapshot, resume, tail, submits, frame;
    int64_t world;
    ReplayRouteRow rows[ROUTE_COMMAND_COUNT];
} route_trace = {.enabled = -1, .phase = -1, .rng = UINT32_C(1980672151)};

_Thread_local ReplayRouteScope *replay_route_scope;
static _Thread_local ReplayRouteRow *route_row;

void replay_route_stage_begin(ReplayRouteScope *scope, unsigned stage) {
    *scope = (ReplayRouteScope){.outer = replay_route_scope, .begin = kern_now_ns(), .stage = stage};
    replay_route_scope = scope;
}

void replay_route_stage_finish(ReplayRouteScope *scope) {
    const uint64_t elapsed = kern_now_ns() - scope->begin;
    replay_route_scope = scope->outer;
    if (scope->outer) scope->outer->children += elapsed;
    route_row->stage_ns[scope->stage] += elapsed >= scope->children ? elapsed - scope->children : 0;
    route_row->stage_calls[scope->stage]++;
    scope->begin = 0;
}

static unsigned replay_route_kind(uint32_t op, int state) {
    if (state) return ROUTE_OP_STATE_OP;
    switch (op) {
    case OP_DRAW: case OP_DRAW_IDX: case OP_DRAW_IDX_IND: return ROUTE_OP_DRAW;
    case OP_DRAW_MESH: case OP_DRAW_MESH_IND: return ROUTE_OP_MESH;
    case OP_DISPATCH: case OP_DISPATCH_IND: return ROUTE_OP_COMPUTE;
    case OP_COPY_B2B: case OP_COPY_B2T: case OP_COPY_T2B: case OP_COPY_T2T:
    case OP_CLEAR_TEX: case OP_CLEAR_BUF: return ROUTE_OP_TRANSFER;
    default: return ROUTE_OP_OTHER;
    }
}

static void replay_route_op(ReplayRouteScope *scope, uint32_t opcode, uint32_t operations, int state) {
    if (route_trace.phase < 0) return;
    ReplayRouteRow *row = &route_trace.rows[state ? ROUTE_STATE_BLOCK : opcode];
    row->units++;
    row->operations += operations;
    route_trace.rng ^= route_trace.rng << 13;
    route_trace.rng ^= route_trace.rng >> 17;
    route_trace.rng ^= route_trace.rng << 5;
    if (route_trace.rng & 15) return;
    row->samples++;
    route_row = row;
    replay_route_stage_begin(scope, ROUTE_BODY);
}

static void replay_route_report(uint64_t now, uint64_t frame, int64_t world) {
    static const char *const stages[] = {
#define ROUTE_STAGE_NAME(stage, label) label,
        ROUTE_STAGES(ROUTE_STAGE_NAME)
#undef ROUTE_STAGE_NAME
    };
    static const char *const kinds[] = {
#define ROUTE_KIND_NAME(kind, label) label,
        ROUTE_KINDS(ROUTE_KIND_NAME)
#undef ROUTE_KIND_NAME
    };
    const int begin = 5 + route_trace.phase * 5;

    rt_log("replay route: start=%d end=%d start_us=%lld end_us=%lld first=%llu next=%llu wall_ns=%llu walk_ns=%llu "
           "setup_ns=%llu snapshot_ns=%llu resume_ns=%llu tail_ns=%llu submits=%llu",
           begin, begin + 5, (long long)route_trace.world, (long long)world, (unsigned long long)route_trace.frame, (unsigned long long)frame,
           (unsigned long long)(now - route_trace.wall), (unsigned long long)(replay_split.walk - route_trace.walk),
           (unsigned long long)(replay_split.setup - route_trace.setup), (unsigned long long)(replay_split.snapshot - route_trace.snapshot),
           (unsigned long long)(replay_split.resume - route_trace.resume), (unsigned long long)(replay_split.tail - route_trace.tail),
           (unsigned long long)(replay_split.submits - route_trace.submits));
    for (unsigned op = 0; op < ROUTE_COMMAND_COUNT; ++op) {
        const ReplayRouteRow *row = &route_trace.rows[op];
        const int state = op == ROUTE_STATE_BLOCK;
        const unsigned kind = replay_route_kind(op, state);
        const char *command = state ? "STATE_BLOCK" : nvn_op_name(op);
        if (!row->units) continue;
        char text[2048];
        size_t at = 0;
        for (unsigned stage = 0; stage < ROUTE_STAGE_COUNT; ++stage) {
            if (!row->stage_calls[stage]) continue;
            int n = snprintf(text + at, sizeof text - at, " %s=%llu/%llu", stages[stage],
                             (unsigned long long)row->stage_ns[stage], (unsigned long long)row->stage_calls[stage]);
            if (n <= 0 || (size_t)n >= sizeof text - at) break;
            at += (size_t)n;
        }
        text[at] = 0;
        rt_log("replay route stages: start=%d kind=%s command=%s units=%llu operations=%llu samples=%llu%s", begin, kinds[kind], command,
               (unsigned long long)row->units, (unsigned long long)row->operations, (unsigned long long)row->samples, text);
    }
}

static void replay_route_submit(void) {
    if (route_trace.enabled < 0) route_trace.enabled = rt_knob("REPLAY_ROUTE_ATTRIBUTION", "0") != 0;
    if (!route_trace.enabled) return;
    const int64_t world = frame_step_world_us();
    const int next = world >= 5000000 && world < 70000000 ? (int)(world / 5000000) - 1 : -1;
    if (route_trace.phase == next) return;
    const uint64_t now = kern_now_ns(), frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (route_trace.phase >= 0) replay_route_report(now, frame, world);
    route_trace.phase = next;
    if (next < 0) return;
    route_trace.wall = now;
    route_trace.world = world;
    route_trace.walk = replay_split.walk;
    route_trace.setup = replay_split.setup;
    route_trace.snapshot = replay_split.snapshot;
    route_trace.resume = replay_split.resume;
    route_trace.tail = replay_split.tail;
    route_trace.submits = replay_split.submits;
    route_trace.frame = frame;
    memset(route_trace.rows, 0, sizeof route_trace.rows);
}
