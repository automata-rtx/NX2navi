// Owner order and timing only. The normal recorder still resolves and emits every operation.
#include "vk_ordered_draw_preflight.h"

enum { OD_STATE_MODES = 12, OD_TYPES = 18, OD_LENGTHS = 7 };
enum {
    OD_STRICT = ORDERED_DRAW_DECLARE | ORDERED_DRAW_BINDINGS | ORDERED_DRAW_TARGETS | ORDERED_DRAW_NO_ALIAS |
        ORDERED_DRAW_NO_FEEDBACK | ORDERED_DRAW_NO_SUBSTITUTE | ORDERED_DRAW_NO_PIPELINE_WAIT |
        ORDERED_DRAW_READONLY | ORDERED_DRAW_NO_QUERY,
    OD_FAMILY = ORDERED_DRAW_DECLARE | ORDERED_DRAW_TARGETS | ORDERED_DRAW_NO_FEEDBACK |
        ORDERED_DRAW_NO_SUBSTITUTE | ORDERED_DRAW_NO_PIPELINE_WAIT | ORDERED_DRAW_READONLY,
};

typedef struct { uint64_t pipeline, program; uint32_t primitive, opcode; } OrderedDrawKey;
typedef struct {
    OrderedDrawKey key;
    uint64_t ns, declare_ns;
    uint32_t count, mixed, reports, pending, state, pending_state;
} OrderedDrawRun;
typedef struct {
    uint64_t ns, declare_ns, lengths[OD_LENGTHS];
    uint32_t draws, runs, mixed, reports, state, longest;
    OrderedDrawRun open;
} OrderedDrawTotals;
typedef struct {
    const VkExec *ex;
    RcRegistryPosition issued;
    VkOrderedDrawEvidence evidence;
    uint64_t began, declared, execute, executed;
    uint32_t opcode, valid, reports, state, pass_change;
} OrderedDrawOp;

static struct {
    uint64_t frame, owner_ns, direct_ns;
    uint32_t submits, observed, issued, barriers, reports, waits, incomplete;
    uint32_t state_spans, state_ops, state_refused;
    uint32_t failures[9];
    uint64_t failure_ns[9], sole_failure_ns[9];
    uint32_t opcode_breaks[OP_COUNT_], report_types[32], report_unknown;
    OrderedDrawTotals types[OD_TYPES];
    uint8_t sampled;
} ordered_draw_frame;
static _Thread_local OrderedDrawOp *ordered_draw_op;
static _Thread_local int ordered_draw_submit;
static int ordered_draw_mode;

static int ordered_draw_equal(OrderedDrawKey a, OrderedDrawKey b) {
    return a.pipeline == b.pipeline && a.program == b.program && a.primitive == b.primitive && a.opcode == b.opcode;
}

static void ordered_draw_flush(OrderedDrawTotals *totals) {
    OrderedDrawRun *run = &totals->open;
    if (run->count) {
        static const uint32_t limits[] = {1, 2, 4, 8, 16, 32};
        unsigned i = 0;
        while (i < sizeof limits / sizeof limits[0] && run->count > limits[i]) ++i;
        ++totals->lengths[i];
        if (run->count >= 2) {
            totals->ns += run->ns;
            totals->declare_ns += run->declare_ns;
            totals->draws += run->count;
            totals->mixed += run->mixed;
            totals->reports += run->reports;
            totals->state += run->state;
            ++totals->runs;
            if (totals->longest < run->count) totals->longest = run->count;
        }
        *run = (OrderedDrawRun){0};
    }
}

static void ordered_draw_push(OrderedDrawTotals *totals, OrderedDrawKey key, uint64_t ns, uint64_t declare_ns, int mixed) {
    OrderedDrawRun *run = &totals->open;
    if (run->count && !ordered_draw_equal(run->key, key)) ordered_draw_flush(totals);
    if (!run->count) run->key = key;
    ++run->count;
    run->ns += ns;
    run->declare_ns += declare_ns;
    run->mixed += mixed;
    run->reports += run->pending;
    run->pending = 0;
    run->state += run->pending_state;
    run->pending_state = 0;
}

static void ordered_draw_cut(int report) {
    if (!ordered_draw_submit) return;
    ordered_draw_frame.barriers++;
    ordered_draw_frame.reports += report;
    for (unsigned i = 0; i < OD_TYPES; ++i) {
        OrderedDrawTotals *totals = &ordered_draw_frame.types[i];
        if (!report || !(i & 1)) ordered_draw_flush(totals);
        else if (totals->open.count) ++totals->open.pending;
    }
}

static void ordered_draw_break_op(unsigned opcode) {
    if (!ordered_draw_submit) return;
    if (opcode < OP_COUNT_ && ordered_draw_frame.types[11].open.count)
        ++ordered_draw_frame.opcode_breaks[opcode];
    ordered_draw_cut(0);
}

static void ordered_draw_frame_close(void) {
    static uint32_t output;
    if (!ordered_draw_frame.sampled || !ordered_draw_frame.submits || output >= 256) return;
    ++output;
    const typeof(ordered_draw_frame) *f = &ordered_draw_frame;
    static const char *const modes[OD_TYPES] = {
        "strict-pipeline", "strict-pipeline-counter-model", "strict-pass", "strict-pass-counter-model",
        "query-pipeline-model", "query-pipeline-counter-model", "query-pass-model", "query-pass-counter-model",
        "family-pipeline", "family-pipeline-counter-model", "family-pass", "family-pass-counter-model",
        "strict-pass-state-model", "strict-pass-state-counter-model",
        "query-pass-state-model", "query-pass-state-counter-model",
        "family-pass-state-model", "family-pass-state-counter-model",
    };
    rt_log("ordered draw frame=%llu submits=%u owner_ns=%llu direct_ns=%llu observed=%u issued=%u "
           "barriers=%u reports=%u excluded_retry_setup_or_nested=%u complete=%u capped=%u "
           "missing=%u/%u/%u/%u/%u/%u/%u/%u/%u",
        (unsigned long long)f->frame, f->submits, (unsigned long long)f->owner_ns,
        (unsigned long long)f->direct_ns, f->observed, f->issued, f->barriers, f->reports, f->waits,
        !f->incomplete, output == 256, f->failures[0], f->failures[1], f->failures[2], f->failures[3],
        f->failures[4], f->failures[5], f->failures[6], f->failures[7], f->failures[8]);
    if (f->incomplete) return;
    char breaks[OP_COUNT_ * 19 + 1];
    char reports[32 * 17 + 32];
    size_t nb = 0, nr = 0;
    breaks[0] = 0;
    reports[0] = 0;
    for (unsigned i = 0; i < OP_COUNT_; ++i)
        if (f->opcode_breaks[i])
            nb += (size_t)snprintf(breaks + nb, sizeof breaks - nb, "%s%u:%u", nb ? "," : "", i, f->opcode_breaks[i]);
    for (unsigned i = 0; i < 32; ++i)
        if (f->report_types[i])
            nr += (size_t)snprintf(reports + nr, sizeof reports - nr, "%s%u:%u", nr ? "," : "", i, f->report_types[i]);
    rt_log("ordered draw cuts frame=%llu ops=%s counters=%s unknown_counter=%u state_spans=%u state_ops=%u state_refused=%u",
           (unsigned long long)f->frame, nb ? breaks : "-", nr ? reports : "-", f->report_unknown,
           f->state_spans, f->state_ops, f->state_refused);
    for (unsigned i = 0; i < 9; ++i)
        if (f->failures[i])
            rt_log("ordered draw reason frame=%llu criterion=%u count=%u ns=%llu sole_ns=%llu",
                (unsigned long long)f->frame, i, f->failures[i], (unsigned long long)f->failure_ns[i],
                (unsigned long long)f->sole_failure_ns[i]);
    for (unsigned i = 0; i < OD_TYPES; ++i) {
        const OrderedDrawTotals *r = &f->types[i];
        rt_log("ordered draw runs frame=%llu mode=%s ns=%llu declare_ns=%llu draws=%u runs=%u mixed=%u reports=%u state=%u "
               "longest=%u lengths=%llu/%llu/%llu/%llu/%llu/%llu/%llu",
            (unsigned long long)f->frame, modes[i], (unsigned long long)r->ns, (unsigned long long)r->declare_ns,
            r->draws, r->runs, r->mixed, r->reports, r->state, r->longest, (unsigned long long)r->lengths[0],
            (unsigned long long)r->lengths[1], (unsigned long long)r->lengths[2], (unsigned long long)r->lengths[3],
            (unsigned long long)r->lengths[4], (unsigned long long)r->lengths[5], (unsigned long long)r->lengths[6]);
    }
}

static void ordered_draw_submit_begin(void) {
    if (!ordered_draw_mode)
        ordered_draw_mode = rt_knob("ORDERED_DRAW_PREFLIGHT", "0") && !cfg_bool("NX2NAVI_REPLAY_ASYNC") ? 1 : -1;
    if (ordered_draw_mode < 0) return;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + 1;
    if (frame != ordered_draw_frame.frame) {
        ordered_draw_frame_close();
        const uint64_t block = frame / 16;
        const uint8_t sampled = frame_step_world_us() >= 0 &&
            frame % 16 == ((block * UINT64_C(0x9e3779b97f4a7c15)) >> 60);
        ordered_draw_frame = (typeof(ordered_draw_frame)){.frame = frame, .sampled = sampled};
    }
    ordered_draw_submit = ordered_draw_frame.sampled;
    if (ordered_draw_submit) ++ordered_draw_frame.submits;
}

static void ordered_draw_submit_end(uint64_t begin, uint64_t end) {
    if (!ordered_draw_submit) return;
    ordered_draw_cut(0);
    if (ordered_draw_op || end < begin ||
        ordered_draw_frame.frame != __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + 1)
        ordered_draw_frame.incomplete = 1;
    else ordered_draw_frame.owner_ns += end - begin;
    ordered_draw_submit = 0;
}

int vk_exec_ordered_draw_observing(const VkExec *ex) {
    return ordered_draw_op && ordered_draw_op->ex == ex && ordered_draw_op->valid &&
        !ordered_draw_op->reports && !ordered_draw_op->state;
}

void vk_exec_ordered_draw_issued(const VkExec *ex, RcRegistryPosition at, const VkOrderedDrawEvidence *evidence) {
    if (!vk_exec_ordered_draw_observing(ex) || !evidence) return;
    if (ordered_draw_op->issued.scene) ordered_draw_op->valid = 0;
    else {
        ordered_draw_op->issued = at;
        ordered_draw_op->evidence = *evidence;
    }
}

static void ordered_draw_pass_change(void) {
    if (!ordered_draw_submit) return;
    if (ordered_draw_op) ordered_draw_op->pass_change = 1;
    ordered_draw_cut(0);
}

static int ordered_draw_local_state(unsigned opcode) {
    switch (opcode) {
    case OP_VIEWPORTS: case OP_SCISSOR: case OP_DEPTH_RANGE: case OP_STENCIL: case OP_POLY_OFFSET:
    case OP_BLEND_COLOR: case OP_DEPTH_CLAMP: case OP_RASTER_DISCARD: case OP_PRIM_RESTART: case OP_COPY_STRIDE:
    case OP_BIND_PROGRAM: case OP_BIND_STATE: case OP_BIND_VATTR: case OP_BIND_VSTREAM: case OP_BIND_VBUF:
    case OP_BIND_UBO: case OP_BIND_SSBO: case OP_BIND_TEX: case OP_BIND_SAMP: case OP_BIND_IMG: case OP_PUSH_CC:
        return 1;
    default: return 0;
    }
}

// The interpreter still applies this exact state. Only a separately modeled segment may cross it.
static unsigned ordered_draw_state_ops(const op_hdr *h, const op_hdr *end, unsigned count) {
    if (count == 1 && !end) return ordered_draw_local_state(h->op);
    if (!end) return 0;
    for (unsigned i = 0; i < count; ++i) {
        const size_t remaining = (const char *)end - (const char *)h;
        if (h >= end || remaining < sizeof *h || h->size < sizeof *h || h->size > remaining ||
            !ordered_draw_local_state(h->op)) return 0;
        h = (const op_hdr *)((const char *)h + h->size);
    }
    return h == end ? count : 0;
}

static void ordered_draw_begin(OrderedDrawOp *op, const VkExec *ex, const op_hdr *h,
                               int serial, uint64_t counter_type, const op_hdr *state_end, unsigned state_count) {
    if (!ordered_draw_submit) return;
    if (ordered_draw_op) {
        ordered_draw_op->valid = 0;
        ordered_draw_cut(0);
        return;
    }
    const unsigned opcode = h->op;
    const int counter = opcode == OP_REPORT_COUNTER &&
        (counter_type == NVN_COUNTER_TYPE_TIMESTAMP || counter_type == NVN_COUNTER_TYPE_TIMESTAMP_TOP);
    const unsigned state = state_count && serial ? ordered_draw_state_ops(h, state_end, state_count) : 0;
    if (opcode == OP_REPORT_COUNTER) {
        if (counter_type < 32) ++ordered_draw_frame.report_types[counter_type];
        else ++ordered_draw_frame.report_unknown;
    }
    if (state_count && !state) ++ordered_draw_frame.state_refused;
    if (!serial || (opcode != OP_DRAW && opcode != OP_DRAW_IDX && !counter && !state)) {
        ordered_draw_break_op(opcode);
        return;
    }
    *op = (OrderedDrawOp){.ex = ex, .opcode = opcode, .reports = counter, .state = state,
        .valid = 1, .began = state ? 0 : kern_now_ns()};
    ordered_draw_op = op;
}

static void ordered_draw_end(OrderedDrawOp *op, RcRegistryPosition at) {
    if (ordered_draw_op != op) return;
    ordered_draw_op = NULL;
    if (op->state) {
        if (!op->valid || op->pass_change) {
            ++ordered_draw_frame.state_refused;
            ordered_draw_break_op(op->opcode);
        } else {
            ++ordered_draw_frame.state_spans;
            ordered_draw_frame.state_ops += op->state;
            if (ordered_draw_frame.types[11].open.count) ++ordered_draw_frame.opcode_breaks[op->opcode];
            for (unsigned i = 0; i < OD_TYPES; ++i) {
                OrderedDrawTotals *totals = &ordered_draw_frame.types[i];
                if (i < OD_STATE_MODES) ordered_draw_flush(totals);
                else if (totals->open.count) totals->open.pending_state += op->state;
            }
        }
        return;
    }
    if (op->reports) {
        if (!op->valid || op->pass_change) ordered_draw_break_op(op->opcode);
        else {
            if (ordered_draw_frame.types[10].open.count)
                ++ordered_draw_frame.opcode_breaks[op->opcode];
            ordered_draw_cut(1);
        }
        return;
    }
    ++ordered_draw_frame.observed;
    if (op->executed < op->execute || op->execute < op->declared || op->declared < op->began) {
        ordered_draw_frame.incomplete = 1;
        ordered_draw_cut(0);
        return;
    }
    const uint64_t ns = op->executed - op->execute;
    ordered_draw_frame.direct_ns += ns;
    const uint32_t flags = op->evidence.flags;
    if (!op->valid || op->pass_change) ++ordered_draw_frame.waits;
    if (!op->valid || op->pass_change || !op->ex->in_pass || !op->issued.scene || rc_registry_position_compare(op->issued, at) ||
        !op->evidence.program || !op->evidence.pipeline) {
        ordered_draw_cut(0);
        return;
    }
    ++ordered_draw_frame.issued;
    const uint32_t missing = OD_STRICT & ~flags;
    for (uint32_t bits = missing; bits; bits &= bits - 1) {
        const unsigned i = (unsigned)__builtin_ctz(bits);
        ++ordered_draw_frame.failures[i];
        ordered_draw_frame.failure_ns[i] += ns;
        if (missing == (1u << i)) ordered_draw_frame.sole_failure_ns[i] += ns;
    }
    const OrderedDrawKey key = {op->evidence.pipeline, op->evidence.program, op->evidence.primitive, op->opcode};
    const uint32_t sampled = ORDERED_DRAW_CPU_SAMPLED | ORDERED_DRAW_NATIVE_SAMPLED;
    for (unsigned i = 0; i < OD_TYPES; ++i) {
        const unsigned level = i < OD_STATE_MODES ? i / 4 : (i - OD_STATE_MODES) / 2;
        const uint32_t mask = level == 0 ? OD_STRICT : level == 1 ? OD_STRICT & ~ORDERED_DRAW_NO_QUERY : OD_FAMILY;
        if ((flags & mask) == mask)
            ordered_draw_push(&ordered_draw_frame.types[i], (i >= OD_STATE_MODES || (i & 2)) ? (OrderedDrawKey){0} : key,
                              ns, op->declared - op->began, (flags & sampled) == sampled);
        else ordered_draw_flush(&ordered_draw_frame.types[i]);
    }
}
