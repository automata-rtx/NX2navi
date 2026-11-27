#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvn_obj.h"

typedef struct VkExec { int in_pass; } VkExec;
static struct { uint64_t frames; } gfx_counters;
static uint64_t now;
static unsigned log_frames;

static uint64_t kern_now_ns(void) { return ++now; }
static int64_t frame_step_world_us(void) { return 0; }
static int rt_knob(const char *name, const char *fallback) {
    assert(strcmp(name, "ORDERED_DRAW_PREFLIGHT") == 0 && strcmp(fallback, "0") == 0);
    return 1;
}
static int cfg_bool(const char *name) {
    assert(strcmp(name, "NX2NAVI_REPLAY_ASYNC") == 0);
    return 0;
}
static void rt_log(const char *fmt, ...) {
    if (strncmp(fmt, "ordered draw frame=", 19) == 0) ++log_frames;
}

#include "vk_ordered_draw_preflight.inc"

static RcRegistryPosition cut = {1, 2};
static VkExec ex = {1};

static void draw(unsigned flags, unsigned pipeline, int incomplete) {
    const op_hdr header = {OP_DRAW, sizeof header};
    const VkOrderedDrawEvidence evidence = {pipeline, 1, 1, flags};
    OrderedDrawOp op;
    ordered_draw_begin(&op, &ex, &header, 1, UINT64_MAX, NULL, 0);
    assert(vk_exec_ordered_draw_observing(&ex));
    op.declared = op.began + 5;
    op.execute = op.declared + 1;
    op.executed = op.execute + 10;
    vk_exec_ordered_draw_issued(&ex, cut, &evidence);
    if (incomplete == 1) vk_exec_ordered_draw_issued(&ex, cut, &evidence);
    if (incomplete == 2) ordered_draw_pass_change();
    if (incomplete == 3) op.executed = op.execute - 1;
    ordered_draw_end(&op, cut);
    cut.ordinal += 2;
}

static void report(uint64_t type) {
    const op_hdr header = {OP_REPORT_COUNTER, sizeof header};
    OrderedDrawOp op;
    ordered_draw_begin(&op, &ex, &header, 1, type, NULL, 0);
    ordered_draw_end(&op, cut);
}

static void state(int unsafe) {
    const op_hdr span[] = {{OP_BIND_TEX, sizeof(op_hdr)}, {unsafe ? OP_UPDATE_UB : OP_SCISSOR, sizeof(op_hdr)}};
    OrderedDrawOp op;
    ordered_draw_begin(&op, &ex, span, 1, UINT64_MAX, span + 2, 2);
    ordered_draw_end(&op, cut);
}

static void reset(void) {
    memset(&ordered_draw_frame, 0, sizeof ordered_draw_frame);
    ordered_draw_submit = 1;
}

int main(void) {
    const unsigned mixed = ORDERED_DRAW_CPU_SAMPLED | ORDERED_DRAW_NATIVE_SAMPLED;
    reset();
    draw(OD_STRICT | mixed, 1, 0);
    draw(OD_STRICT, 2, 0);
    ordered_draw_cut(0);
    assert(ordered_draw_frame.types[0].runs == 0);
    assert(ordered_draw_frame.types[2].ns == 20 && ordered_draw_frame.types[2].declare_ns == 10);
    assert(ordered_draw_frame.types[2].mixed == 1 && ordered_draw_frame.types[2].lengths[1] == 1);

    reset();
    draw(OD_STRICT, 1, 0);
    state(0);
    report(NVN_COUNTER_TYPE_TIMESTAMP);
    draw(OD_STRICT, 2, 0);
    ordered_draw_cut(0);
    assert(ordered_draw_frame.types[2].runs == 0 && ordered_draw_frame.types[12].runs == 0);
    assert(ordered_draw_frame.types[13].runs == 1 && ordered_draw_frame.types[13].ns == 20);
    assert(ordered_draw_frame.types[13].reports == 1 && ordered_draw_frame.types[13].state == 2);

    reset();
    draw(OD_STRICT, 1, 0);
    state(1);
    draw(OD_STRICT, 1, 0);
    report(NVN_COUNTER_TYPE_SAMPLES_PASSED);
    draw(OD_STRICT, 1, 0);
    ordered_draw_cut(0);
    assert(ordered_draw_frame.state_refused == 1 && ordered_draw_frame.report_types[NVN_COUNTER_TYPE_SAMPLES_PASSED] == 1);
    assert(ordered_draw_frame.types[13].runs == 0 && ordered_draw_frame.types[17].runs == 0);

    reset();
    draw(OD_STRICT & ~ORDERED_DRAW_NO_QUERY, 1, 0);
    draw(OD_STRICT & ~(ORDERED_DRAW_NO_ALIAS | ORDERED_DRAW_BINDINGS), 1, 0);
    draw(OD_STRICT & ~ORDERED_DRAW_NO_QUERY, 1, 0);
    draw(OD_STRICT, 1, 0);
    ordered_draw_cut(0);
    assert(ordered_draw_frame.types[2].runs == 0 && ordered_draw_frame.types[6].ns == 20);
    assert(ordered_draw_frame.types[10].ns == 40 && ordered_draw_frame.sole_failure_ns[8] == 20);
    assert(ordered_draw_frame.failure_ns[1] == 10 && ordered_draw_frame.failure_ns[3] == 10);
    assert(!ordered_draw_frame.sole_failure_ns[1] && !ordered_draw_frame.sole_failure_ns[3]);

    reset();
    draw(OD_STRICT, 1, 0);
    draw(OD_STRICT, 1, 1);
    draw(OD_STRICT, 1, 0);
    draw(OD_STRICT, 1, 2);
    draw(OD_STRICT, 1, 0);
    draw(OD_STRICT, 1, 3);
    assert(ordered_draw_frame.observed == 6 && ordered_draw_frame.issued == 3);
    assert(ordered_draw_frame.waits == 2 && ordered_draw_frame.incomplete);
    assert(ordered_draw_frame.types[13].runs == 0);

    reset();
    ordered_draw_submit = 0;
    gfx_counters.frames = 24;
    ordered_draw_submit_begin();
    assert(ordered_draw_submit && ordered_draw_frame.frame == 25);
    draw(OD_STRICT, 1, 0);
    draw(OD_STRICT, 1, 0);
    ordered_draw_submit_end(0, 100);
    assert(log_frames == 0 && ordered_draw_frame.owner_ns == 100 && ordered_draw_frame.types[2].draws == 2);
    ++gfx_counters.frames;
    ordered_draw_submit_begin();
    assert(log_frames == 1 && !ordered_draw_submit);
    puts("Ordered owner timing, pass/state/counter cuts, refused evidence, and frame closure passed");
}
