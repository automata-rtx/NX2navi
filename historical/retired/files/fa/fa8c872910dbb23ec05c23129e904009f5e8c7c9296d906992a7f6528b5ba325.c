#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { OP_DRAW, OP_DRAW_IDX, OP_DRAW_IDX_IND, OP_DRAW_MESH, OP_DRAW_MESH_IND, OP_DISPATCH,
       OP_DISPATCH_IND, OP_COPY_B2B, OP_COPY_B2T, OP_COPY_T2B, OP_COPY_T2T, OP_CLEAR_TEX, OP_CLEAR_BUF };
static struct { uint64_t walk, setup, snapshot, resume, tail, submits; } replay_split;
static struct { uint64_t frames; } gfx_counters;
static uint64_t now = 100;
static int64_t world;
static unsigned reports;
static uint64_t kern_now_ns(void) { return now; }
static int64_t frame_step_world_us(void) { return world; }
static int rt_knob(const char *name, const char *def) {
    assert(!strcmp(name, "REPLAY_ROUTE_ATTRIBUTION") && !strcmp(def, "0"));
    return 1;
}
static void rt_log(const char *fmt, ...) {
    char line[2048];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    assert(n > 0 && (size_t)n < sizeof line);
    ++reports;
}

#include "replay_route_impl.inc"

static void draw(void) {
    ReplayRouteScope op __attribute__((cleanup(replay_route_stage_end))) = {0};
    replay_route_op(&op, OP_DRAW_IDX, 1, 0);
    now += 2;
    ROUTE_STAGE(plan, ROUTE_NAMED_PLAN);
    now += 4;
    {
        ROUTE_STAGE(lock, ROUTE_LOCK);
        now += 3;
    }
    now += 5;
    ROUTE_END(plan);
    now += 2;
}

int main(void) {
    world = 4999999;
    replay_route_submit();
    assert(route_trace.phase < 0);
    world = 5000000;
    replay_route_submit();
    assert(route_trace.phase == 0);
    for (unsigned i = 0; i < 4096; ++i) draw();
    const ReplayRouteRow *row = &route_trace.rows[ROUTE_OP_DRAW];
    const uint64_t samples = row->samples;
    assert(row->units == 4096 && row->operations == 4096 && samples > 180 && samples < 360);
    assert(row->stage_ns[ROUTE_BODY] == samples * 4);
    assert(row->stage_ns[ROUTE_NAMED_PLAN] == samples * 9);
    assert(row->stage_ns[ROUTE_LOCK] == samples * 3);
    assert(row->stage_calls[ROUTE_NAMED_PLAN] == samples && row->stage_calls[ROUTE_LOCK] == samples);
    assert(!replay_route_scope);
    world = 10000000;
    replay_route_submit();
    assert(reports == 2 && route_trace.phase == 1 && !row->units);
    world = 15000000;
    replay_route_submit();
    assert(reports == 3 && route_trace.phase == 2);
    world = 20000000;
    replay_route_submit();
    assert(reports == 4 && route_trace.phase == -1);
    puts("exclusive root, nested lock/plan time, sample counts, and guest-window boundaries verified");
    return 0;
}
