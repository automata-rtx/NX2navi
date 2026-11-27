// Diagnostic snapshots contain copied bytes and scalar identities only. They never extend a resource lifetime.
enum { SPAN_LARGE_BYTES = 512 * 1024, SPAN_CLOSURE_COUNT = 8192 };
static uint64_t span_visit;
static uint64_t span_hash(uint64_t h, const void *bytes, size_t size);
#include "vk_exec_span_stream.inc"

typedef struct {
    uint64_t key, field[SPAN_PARTS];
    SpanShape shape;
    unsigned parts, empty, issued, declaration_reason;
} SpanClosure;
typedef struct {
    uint64_t seen, seen_decl_ns, draw_ns, shapes, literal_equal, normalized_equal, same_generation, comparisons;
    uint64_t command_arguments_changed, guest_bindings_changed, complete, renewable, observed_equal, patch_only;
    uint64_t first_diff[SPAN_PARTS], changed[SPAN_PARTS], unknown[SPAN_PARTS], known_empty[SPAN_PARTS];
    uint64_t declaration_missing[SPAN_DECL_REASONS];
    uint64_t covered_decl_ns, covered_draw_ns;
} SpanTotals;
typedef struct {
    uint64_t key;
    SpanShape shape;
} SpanOccurrence;
typedef struct {
    SpanOccurrence level[2];
    uint64_t field[SPAN_PARTS], start, declared;
    unsigned parts, empty, active, issued, declaration_reason;
} SpanDraw;

static SpanClosure *span_closure;
static SpanTotals span_totals[2];
static uint64_t span_frame = UINT64_MAX, span_windows, span_grouped;
static uint64_t span_draw_candidates, span_origin_missing, span_parent_missing, span_parent_selected;
static uint64_t span_parents, span_large_parents, span_large_observed, span_unindexed, span_child_selected, span_child_missing;
static _Thread_local SpanDraw span_draw;
static _Thread_local struct { uintptr_t cb; uint64_t key; } span_target;

static void span_resume(SpanDraw *interrupted) {
    if (interrupted->active) span_draw = *interrupted;
}

int vk_exec_span_trace_enabled(void) {
    static int option;
    int on = __atomic_load_n(&option, __ATOMIC_RELAXED);
    if (!on) {
        const char *value = getenv("NX2NAVI_EXEC_SPAN_TRACE");
        on = value && value[0] == '1' && !value[1] ? 2 : 1;
        __atomic_store_n(&option, on, __ATOMIC_RELAXED);
    }
    return on == 2;
}

static uint64_t span_hash(uint64_t h, const void *bytes, size_t size) {
    const uint8_t *b = bytes;
    while (size >= sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, b, sizeof word);
        h = (h ^ word) * UINT64_C(0x9e3779b185ebca87);
        size -= sizeof word;
        b += sizeof word;
    }
    for (size_t i = 0; i < size; i++) h = (h ^ b[i]) * UINT64_C(0x9e3779b185ebca87);
    return h ^ (h >> 29);
}

static void span_pass(uintptr_t cb, const VkRenderingInfo *info) {
    const uint64_t header[] = {info->flags, info->layerCount, info->viewMask, info->colorAttachmentCount};
    uint64_t key = span_hash(0, header, sizeof header);
    key = span_hash(key, &info->renderArea, sizeof info->renderArea);
    for (uint32_t i = 0; i < info->colorAttachmentCount + 2; i++) {
        const VkRenderingAttachmentInfo *a = i < info->colorAttachmentCount ? &info->pColorAttachments[i] :
            i == info->colorAttachmentCount ? info->pDepthAttachment : info->pStencilAttachment;
        const uint64_t field[] = {a != NULL, a ? (uintptr_t)a->imageView : 0, a ? a->imageLayout : 0,
            a ? (uintptr_t)a->resolveImageView : 0, a ? a->resolveMode : 0, a ? a->resolveImageLayout : 0,
            a ? a->loadOp : 0, a ? a->storeOp : 0};
        key = span_hash(key, field, sizeof field);
    }
    span_target.cb = cb;
    span_target.key = key;
}

void vk_exec_span_trace_target(uintptr_t cb) {
    if (span_target.cb == cb) vk_exec_span_trace_piece(SPAN_TARGET, &span_target.key, sizeof span_target.key);
}

static void span_observe(SpanOccurrence *out, SpanShape shape, size_t offset, unsigned level) {
    if (!shape.visit) return;
    const uint64_t tuple[] = {shape.shape, offset, level};
    out->key = span_hash(UINT64_C(0x573ab218fe31aa71), tuple, sizeof tuple);
    out->shape = shape;
}

int vk_exec_span_trace_observing(void) { return span_draw.active != 0; }
int vk_exec_span_trace_has(unsigned field) { return (span_draw.parts & (1u << field)) != 0; }

void vk_exec_span_trace_piece(unsigned field, const void *bytes, size_t size) {
    if (!span_draw.active) return;
    unsigned bit = 1u << field;
    uint64_t h = span_draw.parts & bit ? span_draw.field[field] : UINT64_C(0x76dd96894cbc9b8d);
    span_draw.field[field] = span_hash(h ^ size, bytes, size);
    span_draw.parts |= bit;
    span_draw.empty &= ~bit;
}

void vk_exec_span_trace_empty(unsigned field) {
    if (!span_draw.active) return;
    span_draw.parts |= 1u << field;
    span_draw.empty |= 1u << field;
    span_draw.field[field] = 0;
}

void vk_exec_span_trace_decl_missing(unsigned reason) {
    if (span_draw.active) span_draw.declaration_reason = reason;
}

void vk_exec_span_trace_issued(void) {
    if (span_draw.active) span_draw.issued = 1;
}

static void span_compare(SpanTotals *total, const SpanClosure *last, uint64_t elapsed) {
    const unsigned required = (1u << SPAN_PARTS) - 1u;
    const unsigned common = last->parts & span_draw.parts;
    const unsigned common_empty = last->empty & span_draw.empty;
    unsigned first = SPAN_PARTS;
    total->comparisons++;
    for (unsigned i = 0; i < SPAN_PARTS; i++) {
        unsigned bit = 1u << i;
        if (!(common & bit)) {
            total->unknown[i]++;
            continue;
        }
        total->known_empty[i] += (common_empty & bit) != 0;
        if (((last->empty ^ span_draw.empty) & bit) || last->field[i] != span_draw.field[i]) {
            total->changed[i]++;
            if (first == SPAN_PARTS) first = i;
        }
    }
    if (!(common & (1u << SPAN_AUTHORITY))) {
        unsigned reason = span_draw.parts & (1u << SPAN_AUTHORITY) ?
            last->declaration_reason : span_draw.declaration_reason;
        total->declaration_missing[reason]++;
    }
    if (common != required) return;
    total->complete++;
    if (first < SPAN_PARTS) total->first_diff[first]++;
    if (first >= SPAN_OWNER) {
        total->renewable++;
        total->covered_decl_ns += span_draw.declared;
        total->covered_draw_ns += elapsed;
    }
    total->observed_equal += first == SPAN_PARTS;
    total->patch_only += first >= SPAN_DESCRIPTOR_OFFSET && first < SPAN_PARTS;
}

static void span_finish(void) {
    uint64_t elapsed = kern_now_ns() - span_draw.start;
    for (unsigned level = 0; level < 2; level++) {
        const SpanOccurrence *draw = &span_draw.level[level];
        if (!draw->shape.visit) continue;
        SpanTotals *total = &span_totals[level];
        total->seen++;
        total->seen_decl_ns += span_draw.declared;
        total->draw_ns += elapsed;
        SpanClosure *last = &span_closure[draw->key % SPAN_CLOSURE_COUNT];
        const int same_shape = last->key == draw->key && last->shape.visit && last->shape.visit != draw->shape.visit &&
            last->shape.shape == draw->shape.shape && last->shape.bytes == draw->shape.bytes;
        if (same_shape) {
            total->shapes++;
            total->same_generation += draw->shape.generation && last->shape.generation == draw->shape.generation;
            total->literal_equal += last->shape.literal == draw->shape.literal;
            total->normalized_equal += last->shape.normalized == draw->shape.normalized;
            total->command_arguments_changed += last->shape.arguments != draw->shape.arguments;
            total->guest_bindings_changed += last->shape.bindings != draw->shape.bindings;
            if (span_draw.issued && last->issued) span_compare(total, last, elapsed);
        }
        *last = (SpanClosure){.key = draw->key, .shape = draw->shape, .parts = span_draw.parts, .empty = span_draw.empty,
            .issued = span_draw.issued, .declaration_reason = span_draw.declaration_reason};
        memcpy(last->field, span_draw.field, sizeof last->field);
    }
    span_draw.active = 0;
}

static void span_counter_row(char *buffer, size_t capacity, const uint64_t *values, unsigned n) {
    size_t at = 0;
    for (unsigned i = 0; i < n && at < capacity; i++) {
        int rc = snprintf(buffer + at, capacity - at, "%s%llu", i ? "," : "", (unsigned long long)values[i]);
        if (rc < 0 || (size_t)rc >= capacity - at) break;
        at += (size_t)rc;
    }
}

static void span_report(uint64_t frame, int64_t world_us, int final) {
    if (span_frame == UINT64_MAX || (!final && frame / 10 == span_windows)) return;
    span_windows = frame / 10;
    rt_log("exec-span-v2 frame=%llu world_us=%lld final=%d level=coverage candidates=%llu selected=%llu grouped_bytes=%llu "
           "parents=%llu large_parents=%llu large_observed=%llu parent_invalid=%llu unindexed=%llu origin_incomplete=%llu "
           "child_selected=%llu child_invalid=%llu",
           (unsigned long long)frame, (long long)world_us, final, (unsigned long long)span_draw_candidates,
           (unsigned long long)span_parent_selected, (unsigned long long)span_grouped, (unsigned long long)span_parents,
           (unsigned long long)span_large_parents, (unsigned long long)span_large_observed, (unsigned long long)span_parent_missing,
           (unsigned long long)span_unindexed, (unsigned long long)span_origin_missing,
           (unsigned long long)span_child_selected, (unsigned long long)span_child_missing);
    for (unsigned i = 0; i < 2; i++) {
        const SpanTotals *t = &span_totals[i];
        char first[22 * SPAN_PARTS], changed[22 * SPAN_PARTS], unknown[22 * SPAN_PARTS], empty[22 * SPAN_PARTS];
        char declaration[22 * SPAN_DECL_REASONS];
        span_counter_row(first, sizeof first, t->first_diff, SPAN_PARTS);
        span_counter_row(changed, sizeof changed, t->changed, SPAN_PARTS);
        span_counter_row(unknown, sizeof unknown, t->unknown, SPAN_PARTS);
        span_counter_row(empty, sizeof empty, t->known_empty, SPAN_PARTS);
        span_counter_row(declaration, sizeof declaration, t->declaration_missing, SPAN_DECL_REASONS);
        rt_log("exec-span-v2 frame=%llu world_us=%lld final=%d level=%s draws=%llu shape=%llu literal_equal=%llu "
               "normalized_equal=%llu generation=%llu args_changed=%llu guest_bindings_changed=%llu compared=%llu complete=%llu "
               "observed_equal=%llu owner_or_patch=%llu only_patch=%llu declare_ns=%llu replay_ns=%llu "
               "compatible_declare_ns=%llu compatible_replay_ns=%llu first=%s changed=%s unknown=%s empty=%s declaration=%s",
               (unsigned long long)frame, (long long)world_us, final, i ? "child" : "parent",
               (unsigned long long)t->seen, (unsigned long long)t->shapes, (unsigned long long)t->literal_equal,
               (unsigned long long)t->normalized_equal, (unsigned long long)t->same_generation,
               (unsigned long long)t->command_arguments_changed, (unsigned long long)t->guest_bindings_changed,
               (unsigned long long)t->comparisons, (unsigned long long)t->complete, (unsigned long long)t->observed_equal,
               (unsigned long long)t->renewable, (unsigned long long)t->patch_only, (unsigned long long)t->seen_decl_ns,
               (unsigned long long)t->draw_ns, (unsigned long long)t->covered_decl_ns, (unsigned long long)t->covered_draw_ns,
               first, changed, unknown, empty, declaration);
    }
}
