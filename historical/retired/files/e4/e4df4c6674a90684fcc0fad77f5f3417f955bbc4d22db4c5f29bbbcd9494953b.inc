// Diagnostic snapshots contain copied bytes and scalar identities only. They never extend a resource lifetime.
enum {
    SPAN_CAPTURE_BYTES = 512 * 1024,
    SPAN_CAPTURE_COUNT = 16,
    SPAN_CLOSURE_COUNT = 8192,
    SPAN_MISSING = SPAN_PARTS,
    SPAN_REASON_COUNT
};
typedef struct {
    uint64_t shape, content, generation, visit, previous;
    unsigned size, bytes_equal, known;
} SpanShape;
typedef struct {
    SpanShape shape;
    uint8_t bytes[SPAN_CAPTURE_BYTES];
} SpanBytes;
typedef struct {
    uint64_t key, visit, generation, field[SPAN_PARTS];
    unsigned parts, issued;
} SpanClosure;
typedef struct {
    uint64_t seen, seen_decl_ns, draw_ns, shapes, checked_content, content, same_generation, comparisons;
    uint64_t renewable, observed_equal, dynamic_only, dynamic_changes, offset_changes, reason[SPAN_REASON_COUNT];
    uint64_t covered_decl_ns, covered_draw_ns;
} SpanTotals;
typedef struct {
    uint64_t key, visit;
    SpanShape shape;
} SpanOccurrence;
typedef struct {
    SpanOccurrence level[2];
    uint64_t field[SPAN_PARTS], start, declared;
    unsigned parts, active, issued;
} SpanDraw;

static SpanBytes *span_bytes;
static SpanClosure *span_closure;
static SpanTotals span_totals[2];
static uint64_t span_visit, span_frame = UINT64_MAX, span_windows, span_budget[2], span_grouped;
static uint64_t span_draw_candidates, span_origin_missing, span_parent_missing;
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

static SpanShape span_capture(const uint8_t *bytes, size_t size, uint64_t generation, unsigned level) {
    SpanShape out = {0};
    if (!generation || size > SPAN_CAPTURE_BYTES || size > span_budget[level]) return out;
    span_budget[level] -= size;
    uint64_t shape = UINT64_C(0xcbf29ce484222325);
    for (size_t at = 0; at < size;) {
        if (size - at < sizeof(op_hdr)) return out;
        op_hdr h;
        memcpy(&h, bytes + at, sizeof h);
        if (h.size < sizeof h || h.size > size - at) return out;
        shape = span_hash(shape, &h, sizeof h);
        at += h.size;
    }
    unsigned slot = (shape % (SPAN_CAPTURE_COUNT / 2)) * 2 + level;
    SpanBytes *prior = &span_bytes[slot];
    out = (SpanShape){.shape = shape, .content = span_hash(shape, bytes, size), .generation = generation,
        .visit = ++span_visit, .size = (unsigned)size, .known = prior->shape.shape == shape && prior->shape.size == size};
    out.previous = out.known ? prior->shape.visit : 0;
    out.bytes_equal = out.known && prior->shape.content == out.content && !memcmp(prior->bytes, bytes, size);
    memcpy(prior->bytes, bytes, size);
    prior->shape = out;
    return out;
}

static void span_observe(SpanOccurrence *out, SpanShape shape, size_t offset, unsigned level) {
    if (!shape.visit) return;
    const uint64_t tuple[] = {shape.shape, offset, level};
    out->key = span_hash(UINT64_C(0x573ab218fe31aa71), tuple, sizeof tuple);
    out->visit = shape.visit;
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
}

void vk_exec_span_trace_issued(void) {
    if (span_draw.active) span_draw.issued = 1;
}

static void span_finish(void) {
    uint64_t elapsed = kern_now_ns() - span_draw.start;
    for (unsigned level = 0; level < 2; level++) {
        SpanOccurrence *draw = &span_draw.level[level];
        if (!draw->visit) continue;
        SpanTotals *total = &span_totals[level];
        total->seen++;
        total->seen_decl_ns += span_draw.declared;
        total->draw_ns += elapsed;
        SpanClosure *last = &span_closure[draw->key % SPAN_CLOSURE_COUNT];
        const int repeat = last->key == draw->key && last->visit && last->visit != draw->visit;
        if (repeat) {
            total->shapes++;
            total->same_generation += last->generation == draw->shape.generation;
            const int comparable = draw->shape.previous == last->visit;
            total->checked_content += comparable;
            total->content += comparable && draw->shape.bytes_equal;
        }
        if (repeat && span_draw.issued && last->issued) {
            total->comparisons++;
            total->dynamic_changes += ((last->parts & (1u << SPAN_DYNAMIC)) &&
                last->field[SPAN_DYNAMIC] != span_draw.field[SPAN_DYNAMIC]);
            total->offset_changes += ((last->parts & span_draw.parts & (1u << SPAN_OFFSET)) &&
                last->field[SPAN_OFFSET] != span_draw.field[SPAN_OFFSET]);
            unsigned first = SPAN_MISSING;
            const unsigned required = (1u << SPAN_PARTS) - 1u;
            if ((last->parts & span_draw.parts) == required) {
                for (first = 0; first < SPAN_PARTS && last->field[first] == span_draw.field[first]; first++);
                if (first >= SPAN_OWNER) {
                    total->renewable++;
                    total->covered_decl_ns += span_draw.declared;
                    total->covered_draw_ns += elapsed;
                }
                total->observed_equal += first == SPAN_PARTS;
                total->dynamic_only += first == SPAN_OFFSET || first == SPAN_DYNAMIC;
            }
            if (first < SPAN_PARTS || (last->parts & span_draw.parts) != required)
                total->reason[first]++;
        }
        *last = (SpanClosure){.key = draw->key, .visit = draw->visit, .generation = draw->shape.generation,
            .parts = span_draw.parts, .issued = span_draw.issued};
        memcpy(last->field, span_draw.field, sizeof last->field);
    }
    span_draw.active = 0;
}

static void span_report(uint64_t frame, int64_t world_us, int final) {
    if (span_frame == UINT64_MAX || (!final && frame / 10 == span_windows)) return;
    span_windows = frame / 10;
    for (unsigned i = 0; i < 2; i++) {
        const SpanTotals *t = &span_totals[i];
        rt_log("exec-span frame=%llu level=%s world_us=%lld final=%d draws=%llu shape=%llu content_checked=%llu content=%llu generation=%llu compared=%llu "
               "observed_equal=%llu owner_or_patch=%llu only_patch=%llu dynamic_changes=%llu offset_changes=%llu "
               "declare_ns=%llu replay_ns=%llu compatible_declare_ns=%llu compatible_replay_ns=%llu "
               "first_diff(pipeline,target,descriptors,table,vertex,index,authority,owner,offset,dynamic,missing)="
               "%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu candidates=%llu grouped_bytes=%llu "
               "origin_unknown=%llu parent_missing=%llu",
               (unsigned long long)frame, i ? "child" : "parent", (long long)world_us, final,
               (unsigned long long)t->seen, (unsigned long long)t->shapes, (unsigned long long)t->checked_content,
               (unsigned long long)t->content,
               (unsigned long long)t->same_generation, (unsigned long long)t->comparisons,
               (unsigned long long)t->observed_equal, (unsigned long long)t->renewable,
               (unsigned long long)t->dynamic_only, (unsigned long long)t->dynamic_changes,
               (unsigned long long)t->offset_changes,
               (unsigned long long)t->seen_decl_ns, (unsigned long long)t->draw_ns,
               (unsigned long long)t->covered_decl_ns, (unsigned long long)t->covered_draw_ns,
               (unsigned long long)t->reason[SPAN_PIPELINE], (unsigned long long)t->reason[SPAN_TARGET],
               (unsigned long long)t->reason[SPAN_DESCRIPTOR], (unsigned long long)t->reason[SPAN_TABLE],
               (unsigned long long)t->reason[SPAN_VERTEX], (unsigned long long)t->reason[SPAN_INDEX],
               (unsigned long long)t->reason[SPAN_AUTHORITY], (unsigned long long)t->reason[SPAN_OWNER],
               (unsigned long long)t->reason[SPAN_OFFSET], (unsigned long long)t->reason[SPAN_DYNAMIC],
               (unsigned long long)t->reason[SPAN_MISSING], (unsigned long long)span_draw_candidates,
               (unsigned long long)span_grouped, (unsigned long long)span_origin_missing,
               (unsigned long long)span_parent_missing);
    }
}
