// A bounded sidecar for recording provenance. Byte offsets survive copying and submit-time handle resolution.
enum { SPAN_RECORDING_SLOTS = 8, SPAN_ORIGIN_SLOTS = 8192 };
typedef struct {
    const cmd_t *recorder;
    ExecSpanOrigins origin;
} SpanRecording;

static _Thread_local SpanRecording span_recording[SPAN_RECORDING_SLOTS];
static ExecSpanOrigins *span_origins; // copy_lock, allocated only for the diagnostic

static SpanRecording *span_find_recording(const cmd_t *recorder, int begin) {
    unsigned index = ((uintptr_t)recorder >> 4) % SPAN_RECORDING_SLOTS;
    SpanRecording *entry = &span_recording[index];
    if (begin) *entry = (SpanRecording){.recorder = recorder};
    return entry->recorder == recorder ? entry : NULL;
}

static void span_note_recording(const cmd_t *recorder, const copy_prefix *child, size_t size) {
    SpanRecording *entry = span_find_recording(recorder, 0);
    if (!entry) return;
    ExecSpanOrigins *origin = &entry->origin;
    if (origin->count == SPAN_CHILD_MAX) {
        origin->incomplete = 1;
        return;
    }
    size_t offset = (size_t)(recorder->cur - recorder->seg);
    origin->child[origin->count++] = (ExecSpanOrigin){child->made_at, offset, offset + size};
}

static void span_publish_recording(const cmd_t *recorder, uint64_t generation) {
    SpanRecording *entry = span_find_recording(recorder, 0);
    if (!span_origins) span_origins = calloc(SPAN_ORIGIN_SLOTS, sizeof *span_origins);
    if (!span_origins) return;
    ExecSpanOrigins *out = &span_origins[generation % SPAN_ORIGIN_SLOTS];
    *out = entry ? entry->origin : (ExecSpanOrigins){.incomplete = 1};
    out->generation = generation;
    if (entry) entry->recorder = NULL;
}

ExecSpanOrigins nvn_exec_span_origins(uint64_t handle) {
    ExecSpanOrigins out = {0};
    plat_mutex_lock_shared(&copy_lock);
    const copy_prefix *pf = nvn_hm_get(&copy_indexed, &handle);
    if (pf) {
        const ExecSpanOrigins *entry = span_origins ? &span_origins[pf->made_at % SPAN_ORIGIN_SLOTS] : NULL;
        out = entry && entry->generation == pf->made_at ? *entry :
            (ExecSpanOrigins){.generation = pf->made_at, .incomplete = 1};
    }
    plat_mutex_unlock_shared(&copy_lock);
    return out;
}
