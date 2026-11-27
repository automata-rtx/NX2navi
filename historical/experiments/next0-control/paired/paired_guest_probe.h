#ifndef PAIRED_GUEST_PROBE_H
#define PAIRED_GUEST_PROBE_H

#include <stddef.h>
#include <stdint.h>

/* Each draw is registered once in source order. Keep its handle through any replay or deferred emission. */
enum PgDrawKind {
    PG_DRAW_ARRAYS = 1, PG_DRAW_INDEXED, PG_DRAW_INDEXED_INDIRECT,
    PG_DRAW_MESH, PG_DRAW_MESH_INDIRECT
};

enum PgLane {
    PG_OWNER, PG_WORKER, PG_NAMED_WORKER, PG_OWNER_HELP, PG_LANE_COUNT
};

enum PgStage {
    PG_DECLARE, PG_EXEC, PG_PREFIX, PG_RETRY, PG_RETIRE,
    PG_DRAW_PREP, PG_DRAW_REUSE, PG_DRAW_BIND, PG_WORKER_JOIN,
    PG_GROUP_FRONT, PG_TEXTURE, PG_BUFFER, PG_PIPELINE, PG_PASS,
    PG_SUBMIT, PG_WAIT, PG_DRAW_TARGET, PG_DRAW_SHADER, PG_DRAW_PIPELINE,
    PG_DRAW_STATE, PG_DRAW_DESCRIPTOR, PG_DRAW_POOL, PG_REGISTRATION, PG_SIGNATURE,
    PG_DRAW_ISSUE, PG_DRAW_RESOLVE,
    PG_STAGE_COUNT
};

enum PgBoundaryKind {
    PG_PASS_BEGIN = 1, PG_PASS_END, PG_HOST_SUBMIT, PG_PRESENT,
    PG_GROUP_BEGIN, PG_GROUP_END, PG_HOST_SUBMIT_RETURN, PG_PRESENT_RETURN,
    PG_PASS_SPLIT, PG_PREFIX_SPLIT, PG_PARKED, PG_GROUP_READY, PG_REC_RETURN, PG_UNSUPPORTED
};

enum PgGroupKind {
    PG_ORDINARY_GROUP = 1, PG_NAMED_GROUP = 2
};

enum PgBindingFlag {
    PG_BIND_MEMO_ATTEMPT = 1u, PG_BIND_MEMO_HIT = 2u, PG_BIND_PREP_RESOLVE = 4u,
    PG_BIND_PREP_HIT = 8u, PG_BIND_LIVE_RESOLVE = 16u
};

void pg_submit_begin(uint64_t submit_seq, uint64_t app_frame, int64_t world_us);
void pg_submit_end(uint64_t submit_seq);
void pg_flush_due(int64_t world_us);
int pg_capture_submit(uint64_t submit_seq);
void pg_original_op(uint64_t submit_seq, const char *name);
uint32_t pg_draw(uint64_t submit_seq, uint32_t kind, const uint32_t *shape,
                 size_t shape_count, uint64_t shader, uint64_t pass);
void pg_draw_tags(uint64_t shader, uint64_t pass);
void pg_draw_group(unsigned group);
void pg_binding(unsigned flags, uint64_t identity);
uint32_t pg_enter(uint32_t id, unsigned lane);
uint32_t pg_context_only(uint32_t id, unsigned lane);
uint32_t pg_current_draw(void);
void pg_leave(uint32_t previous);
void pg_retry(void);
void pg_issue(unsigned count);
void pg_issue_lane(unsigned lane, unsigned count);
uint64_t pg_start(void);
void pg_stop(uint64_t start, unsigned stage);
void pg_boundary(unsigned kind, uint64_t submit_seq);
void pg_boundary_at(unsigned kind, uint64_t submit_seq, uint64_t ns);

#endif

#if defined(PAIRED_GUEST_PROBE_IMPLEMENTATION) && !defined(PAIRED_GUEST_PROBE_DEFINED)
#define PAIRED_GUEST_PROBE_DEFINED

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PG_CLOCK
uint64_t kern_now_ns(void);
#define PG_CLOCK kern_now_ns
#endif

#ifndef PG_DRAW_LIMIT
#define PG_DRAW_LIMIT 524288u
#endif
#ifndef PG_SUBMIT_LIMIT
#define PG_SUBMIT_LIMIT 16384u
#endif
#ifndef PG_BOUNDARY_LIMIT
#define PG_BOUNDARY_LIMIT 65536u
#endif

#define PG_VERSION 1u
#define PG_LANE_BITS 2u
#define PG_LANE_MASK ((1u << PG_LANE_BITS) - 1u)
#define PG_DEFAULT_BEGIN INT64_C(10000000)
#define PG_DEFAULT_END INT64_C(13000000)
#define PG_SLICE_PERIOD INT64_C(250000)
#define PG_SLICE_WIDTH INT64_C(100000)
#define PG_FLUSH_DELAY INT64_C(500000)
#define PG_CLOSED (UINT32_C(1) << 31)
#define PG_HASH_INIT UINT64_C(14695981039346656037)
#define PG_HASH_PRIME UINT64_C(1099511628211)

enum PgError {
    PG_FULL_DRAW = 1u, PG_FULL_SUBMIT = 2u, PG_FULL_BOUNDARY = 4u,
    PG_INVALID_CONFIG = 8u, PG_OOM = 16u, PG_INVALID_DURATION = 32u,
    PG_MISSING_RETURN = 64u, PG_BAD_SHAPE = 128u
};

typedef struct {
    char magic[8];
    uint32_t version, header_size, draw_size, submit_size, boundary_size;
    uint32_t flags, draws, submits, boundaries, lane_count, stage_count, padding;
    int64_t begin_us, end_us, slice_period_us, slice_width_us;
} PgHeader;

typedef struct {
    uint64_t shape, shader, pass;
    uint32_t submit, ordinal, kind, groups;
    uint32_t executions[PG_LANE_COUNT], retries[PG_LANE_COUNT], issues[PG_LANE_COUNT];
    uint32_t ns[2][PG_STAGE_COUNT], conflicts, original_ordinal;
    uint64_t binding_identity;
    uint32_t binding_flags, binding_conflicts;
} PgDraw;

typedef struct {
    uint64_t seq, frame, begin_ns, end_ns;
    int64_t world_us;
    uint64_t opcode_hash;
    uint32_t first_draw, draws, original_ops, padding;
    uint64_t owner_ns[PG_STAGE_COUNT];
} PgSubmit;

typedef struct {
    uint64_t ns, seq;
    uint32_t draw, kind;
} PgBoundary;

_Static_assert(PG_DRAW_LIMIT <= (UINT32_MAX >> PG_LANE_BITS), "draw handles fit");
_Static_assert(PG_LANE_COUNT == (1u << PG_LANE_BITS), "lane handles fit");
_Static_assert(sizeof(PgHeader) == 88, "trace header layout");
_Static_assert(sizeof(PgDraw) == 320, "draw row layout");
_Static_assert(sizeof(PgSubmit) == 272, "submission row layout");
_Static_assert(sizeof(PgBoundary) == 24, "boundary row layout");

static struct {
    const char *path;
    int initialized;
    uint32_t errors, draw_count, submit_count, boundary_count, boundary_writers;
    int64_t begin_us, end_us;
    uint64_t visible_seq;
    uint32_t published_submits;
    PgDraw *draw;
    PgSubmit *submit;
    PgBoundary *boundary;
} pg_trace;

static _Thread_local uint32_t pg_context;
static _Thread_local uint32_t pg_current_submit;

static void pg_error(uint32_t flag) {
    __atomic_fetch_or(&pg_trace.errors, flag, __ATOMIC_RELAXED);
}

static void pg_dump(void) {
    for (uint32_t i = 0; i < pg_trace.submit_count; ++i)
        if (!pg_trace.submit[i].end_ns) pg_error(PG_MISSING_RETURN);
    const uint32_t attempted = __atomic_load_n(&pg_trace.boundary_count, __ATOMIC_RELAXED);
    const PgHeader header = {
        .magic = "PGDRAW1", .version = PG_VERSION, .header_size = sizeof(PgHeader),
        .draw_size = sizeof(PgDraw), .submit_size = sizeof(PgSubmit), .boundary_size = sizeof(PgBoundary),
        .flags = __atomic_load_n(&pg_trace.errors, __ATOMIC_RELAXED), .draws = pg_trace.draw_count,
        .submits = pg_trace.submit_count, .boundaries = attempted > PG_BOUNDARY_LIMIT ? PG_BOUNDARY_LIMIT : attempted,
        .lane_count = PG_LANE_COUNT, .stage_count = PG_STAGE_COUNT,
        .begin_us = pg_trace.begin_us, .end_us = pg_trace.end_us,
        .slice_period_us = PG_SLICE_PERIOD, .slice_width_us = PG_SLICE_WIDTH
    };
    FILE *out = fopen(pg_trace.path, "wb");
    if (!out) {
        fputs("paired guest probe: cannot open trace\n", stderr);
        return;
    }
    const int ok =
        fwrite(&header, sizeof header, 1, out) == 1 &&
        (!header.submits || fwrite(pg_trace.submit, sizeof(PgSubmit), header.submits, out) == header.submits) &&
        (!header.draws || fwrite(pg_trace.draw, sizeof(PgDraw), header.draws, out) == header.draws) &&
        (!header.boundaries || fwrite(pg_trace.boundary, sizeof(PgBoundary), header.boundaries, out) == header.boundaries);
    const int closed = fclose(out);
    if (!ok || closed != 0) fputs("paired guest probe: incomplete trace write\n", stderr);
}

static int64_t pg_read_us(const char *name, int64_t fallback) {
    const char *text = getenv(name);
    if (!text) return fallback;
    char *end;
    const long long us = strtoll(text, &end, 10);
    if (end == text || *end || us < 0 || us > INT64_C(3600000000)) {
        pg_error(PG_INVALID_CONFIG);
        return fallback;
    }
    return us;
}

static void pg_init(void) {
    pg_trace.initialized = 1;
    pg_trace.path = getenv("NX2NAVI_PAIRED_GUEST_TRACE");
    if (!pg_trace.path || !*pg_trace.path) {
        pg_trace.path = NULL;
        return;
    }
    pg_trace.begin_us = pg_read_us("NX2NAVI_PAIRED_GUEST_BEGIN_US", PG_DEFAULT_BEGIN);
    pg_trace.end_us = pg_read_us("NX2NAVI_PAIRED_GUEST_END_US", PG_DEFAULT_END);
    if (pg_trace.end_us <= pg_trace.begin_us) pg_error(PG_INVALID_CONFIG);
    if (pg_trace.errors) return;
    pg_trace.draw = calloc(PG_DRAW_LIMIT, sizeof(PgDraw));
    pg_trace.submit = calloc(PG_SUBMIT_LIMIT, sizeof(PgSubmit));
    pg_trace.boundary = calloc(PG_BOUNDARY_LIMIT, sizeof(PgBoundary));
    if (!pg_trace.draw || !pg_trace.submit || !pg_trace.boundary) pg_error(PG_OOM);
}

void pg_submit_begin(uint64_t submit_seq, uint64_t app_frame, int64_t world_us) {
    if (!pg_trace.initialized) pg_init();
    if (!pg_trace.path) return;
    if (__atomic_load_n(&pg_trace.boundary_writers, __ATOMIC_RELAXED) & PG_CLOSED) return;
    if (pg_current_submit) pg_error(PG_MISSING_RETURN);
    pg_current_submit = 0;
    if (world_us < pg_trace.begin_us || world_us >= pg_trace.end_us ||
        (world_us - pg_trace.begin_us) % PG_SLICE_PERIOD >= PG_SLICE_WIDTH ||
        __atomic_load_n(&pg_trace.errors, __ATOMIC_RELAXED)) {
        __atomic_store_n(&pg_trace.visible_seq, 0, __ATOMIC_RELAXED);
        return;
    }
    if (pg_trace.submit_count == PG_SUBMIT_LIMIT) {
        pg_error(PG_FULL_SUBMIT);
        return;
    }
    PgSubmit *submit = &pg_trace.submit[pg_trace.submit_count++];
    *submit = (PgSubmit){
        .seq = submit_seq, .frame = app_frame, .world_us = world_us,
        .begin_ns = PG_CLOCK(), .first_draw = pg_trace.draw_count + 1, .opcode_hash = PG_HASH_INIT
    };
    pg_current_submit = pg_trace.submit_count;
    __atomic_store_n(&pg_trace.published_submits, pg_trace.submit_count, __ATOMIC_RELEASE);
    __atomic_store_n(&pg_trace.visible_seq, submit_seq, __ATOMIC_RELAXED);
}

int pg_capture_submit(uint64_t submit_seq) {
    return pg_current_submit && pg_trace.submit[pg_current_submit - 1].seq == submit_seq;
}

void pg_original_op(uint64_t submit_seq, const char *name) {
    if (!pg_capture_submit(submit_seq)) return;
    PgSubmit *submit = &pg_trace.submit[pg_current_submit - 1];
    const unsigned char *c = (const unsigned char *)name;
    do {
        submit->opcode_hash = (submit->opcode_hash ^ *c) * PG_HASH_PRIME;
    } while (*c++);
    submit->original_ops++;
}

void pg_submit_end(uint64_t submit_seq) {
    if (!pg_current_submit) return;
    if (!pg_capture_submit(submit_seq)) pg_error(PG_MISSING_RETURN);
    pg_trace.submit[pg_current_submit - 1].end_ns = PG_CLOCK();
    pg_current_submit = 0;
}

/* The serialized submitter calls this after related replay and tape jobs have joined.
 * The real process can exit without running atexit handlers. Native queue callbacks may
 * still be recording boundaries, so close their admission and let in-flight writes finish. */
void pg_flush_due(int64_t world_us) {
    if (!pg_trace.path || world_us < pg_trace.end_us + PG_FLUSH_DELAY) return;
    uint32_t state = __atomic_fetch_or(&pg_trace.boundary_writers, PG_CLOSED, __ATOMIC_ACQ_REL);
    if (state & PG_CLOSED) return;
    while (state != PG_CLOSED)
        state = __atomic_load_n(&pg_trace.boundary_writers, __ATOMIC_ACQUIRE);
    __atomic_store_n(&pg_trace.visible_seq, 0, __ATOMIC_RELAXED);
    pg_dump();
}

uint32_t pg_draw(uint64_t submit_seq, uint32_t kind, const uint32_t *shape, size_t shape_count,
                 uint64_t shader, uint64_t pass) {
    if (!pg_capture_submit(submit_seq)) return 0;
    if (pg_trace.draw_count == PG_DRAW_LIMIT) {
        pg_error(PG_FULL_DRAW);
        return 0;
    }
    if (!shape || !shape_count || shape_count > 16) {
        pg_error(PG_BAD_SHAPE);
        return 0;
    }
    /* FNV-1a over the canonical uint32 words in little-endian order, never over a payload or pointer. */
    uint64_t hash = PG_HASH_INIT;
    for (size_t i = 0; i < shape_count; ++i) {
        uint32_t word = shape[i];
        for (unsigned byte = 0; byte < 4; ++byte, word >>= 8)
            hash = (hash ^ (word & 255u)) * PG_HASH_PRIME;
    }
    PgDraw *draw = &pg_trace.draw[pg_trace.draw_count++];
    draw->shape = hash;
    draw->shader = shader;
    draw->pass = pass;
    draw->kind = kind;
    draw->submit = pg_current_submit;
    draw->original_ordinal = pg_trace.submit[pg_current_submit - 1].original_ops;
    draw->ordinal = ++pg_trace.submit[pg_current_submit - 1].draws;
    return pg_trace.draw_count;
}

uint32_t pg_current_draw(void) {
    return pg_context >> PG_LANE_BITS;
}

static PgDraw *pg_context_draw(void) {
    const uint32_t id = pg_current_draw();
    return id ? &pg_trace.draw[id - 1] : NULL;
}

static void pg_merge_tag(uint64_t *target, uint64_t value, uint32_t *conflicts, unsigned flag) {
    if (!value) return;
    uint64_t current = 0;
    if (!__atomic_compare_exchange_n(target, &current, value, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) &&
        current != value)
        __atomic_fetch_or(conflicts, flag, __ATOMIC_RELAXED);
}

void pg_draw_tags(uint64_t shader, uint64_t pass) {
    PgDraw *draw = pg_context_draw();
    if (!draw) return;
    pg_merge_tag(&draw->shader, shader, &draw->conflicts, 1);
    pg_merge_tag(&draw->pass, pass, &draw->conflicts, 2);
}

void pg_draw_group(unsigned group) {
    PgDraw *draw = pg_context_draw();
    if (draw) __atomic_fetch_or(&draw->groups, group, __ATOMIC_RELAXED);
}

/* A binding identity only groups observed attempts in the same process. */
void pg_binding(unsigned flags, uint64_t identity) {
    PgDraw *draw = pg_context_draw();
    if (!draw) return;
    __atomic_fetch_or(&draw->binding_flags, flags, __ATOMIC_RELAXED);
    pg_merge_tag(&draw->binding_identity, identity, &draw->binding_conflicts, 1);
}

uint32_t pg_context_only(uint32_t id, unsigned lane) {
    const uint32_t previous = pg_context;
    pg_context = (id << PG_LANE_BITS) | lane;
    return previous;
}

uint32_t pg_enter(uint32_t id, unsigned lane) {
    const uint32_t previous = pg_context_only(id, lane);
    PgDraw *draw = pg_context_draw();
    if (draw) __atomic_fetch_add(&draw->executions[lane], 1, __ATOMIC_RELAXED);
    return previous;
}

void pg_leave(uint32_t previous) {
    pg_context = previous;
}

void pg_retry(void) {
    PgDraw *draw = pg_context_draw();
    if (draw) __atomic_fetch_add(&draw->retries[pg_context & PG_LANE_MASK], 1, __ATOMIC_RELAXED);
}

void pg_issue(unsigned count) {
    pg_issue_lane(pg_context & PG_LANE_MASK, count);
}

void pg_issue_lane(unsigned lane, unsigned count) {
    PgDraw *draw = pg_context_draw();
    if (draw) __atomic_fetch_add(&draw->issues[lane], count, __ATOMIC_RELAXED);
}

uint64_t pg_start(void) {
    return pg_current_submit || pg_current_draw() ? PG_CLOCK() : 0;
}

void pg_stop(uint64_t start, unsigned stage) {
    if (!start) return;
    const uint64_t elapsed = PG_CLOCK() - start;
    PgDraw *draw = pg_context_draw();
    if (!draw) {
        if (pg_current_submit) pg_trace.submit[pg_current_submit - 1].owner_ns[stage] += elapsed;
        return;
    }
    const unsigned lane = pg_context & PG_LANE_MASK;
    const unsigned worker = lane == PG_WORKER || lane == PG_NAMED_WORKER;
    if (elapsed > UINT32_MAX) {
        pg_error(PG_INVALID_DURATION);
        return;
    }
    const uint32_t before = __atomic_fetch_add(&draw->ns[worker][stage], (uint32_t)elapsed, __ATOMIC_RELAXED);
    if (before > UINT32_MAX - elapsed) pg_error(PG_INVALID_DURATION);
}

static int pg_has_submit(uint64_t seq) {
    uint32_t start = 0;
    uint32_t end = __atomic_load_n(&pg_trace.published_submits, __ATOMIC_ACQUIRE);
    while (start < end) {
        const uint32_t mid = start + (end - start) / 2;
        const uint64_t candidate = pg_trace.submit[mid].seq;
        if (candidate == seq) return 1;
        if (candidate < seq) start = mid + 1;
        else end = mid;
    }
    return 0;
}

void pg_boundary_at(unsigned kind, uint64_t submit_seq, uint64_t ns) {
    const uint32_t id = pg_current_draw();
    const uint64_t visible = __atomic_load_n(&pg_trace.visible_seq, __ATOMIC_RELAXED);
    if (!submit_seq)
        submit_seq = id ? pg_trace.submit[pg_trace.draw[id - 1].submit - 1].seq : visible;
    if (!submit_seq || (!id && visible != submit_seq && !pg_has_submit(submit_seq))) return;
    uint32_t state = __atomic_load_n(&pg_trace.boundary_writers, __ATOMIC_RELAXED);
    do {
        if (state & PG_CLOSED) return;
    } while (!__atomic_compare_exchange_n(&pg_trace.boundary_writers, &state, state + 1, 1,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
    const uint32_t slot = __atomic_fetch_add(&pg_trace.boundary_count, 1, __ATOMIC_RELAXED);
    if (slot < PG_BOUNDARY_LIMIT)
        pg_trace.boundary[slot] = (PgBoundary){ns ? ns : PG_CLOCK(), submit_seq, id, kind};
    else pg_error(PG_FULL_BOUNDARY);
    __atomic_fetch_sub(&pg_trace.boundary_writers, 1, __ATOMIC_RELEASE);
}

void pg_boundary(unsigned kind, uint64_t submit_seq) {
    pg_boundary_at(kind, submit_seq, 0);
}
#endif
