from pathlib import Path
import difflib
stage=Path('build/private-inline-update-backing')
patch=[]
def edit(name,fn):
 p=Path(name);a=p.read_text();b=fn(a);assert a!=b
 (stage/p).write_text(b,encoding='utf-8',newline='\n');patch.extend(difflib.unified_diff(a.splitlines(keepends=True),b.splitlines(keepends=True),'a/'+name,'b/'+name))
def once(s,a,b):
 assert s.count(a)==1,(s.count(a),a[:135]);return s.replace(a,b,1)

def header(s):
 a='RcRegistryResult rc_registry_gpu_capture_end(RcRegistry *, RcRegistryGpuCapture *);'
 return once(s,a,a+'''
// One actual recorder owns this interval of the same bounded visibility history. A known immutable inline
// output can serve a later ordered read only if no intervening producer changed that backing coverage.
RcRegistryResult rc_registry_produced_scene_begin(RcRegistry *, uint64_t scene);
RcRegistryResult rc_registry_produced_scene_end(RcRegistry *, uint64_t scene);
RcRegistryResult rc_registry_read_produced_at(RcRegistry *, const RcInterval *, uint32_t count,
                                              RcRegistryPosition output, RcRegistryPosition read);''')

def source(s):
 s=once(s,'RcRegistryPosition position, visibility_position;', 'RcRegistryPosition position, visibility_position, visibility_latest;')
 s=once(s,'typedef struct { RcSourceRange range; RcRegistryPosition producer; } GpuVisibility;',
          'typedef struct { RcSourceRange range; RcRegistryPosition producer, latest; } GpuVisibility;')
 s=once(s,'    uint64_t gpu_visible_sequence, gpu_capture_release_epoch;', '''    uint64_t gpu_visible_sequence, gpu_capture_release_epoch;
    uint64_t produced_scene, produced_begin;
    RcRegistryPosition produced_lost;
    int produced_lost_unknown;''')
 s=once(s,'''static void gpu_visibility_note(RcRegistry *r, RcSourceRange range, RcRegistryPosition producer) {
    if (!r->active_gpu_captures || range.backing == RC_GUEST_COMPATIBILITY_BACKING) return;
    uint32_t i = r->active_gpu_captures;
    for (; i; i = r->gpu_captures[i].next)
        if (gpu_capture_overlaps(&r->gpu_captures[i], range)) break;
    if (!i) return;''','''static void gpu_visibility_note(RcRegistry *r, RcSourceRange range, RcRegistryPosition producer,
                                RcRegistryPosition latest) {
    if (range.backing == RC_GUEST_COMPATIBILITY_BACKING) return;
    int produced = r->produced_scene && (!rc_registry_position_valid(latest) || latest.scene >= r->produced_scene) &&
        (!rc_registry_position_valid(producer) || producer.scene <= r->produced_scene);
    uint32_t i = r->active_gpu_captures;
    if (!produced) {
        for (; i; i = r->gpu_captures[i].next)
            if (gpu_capture_overlaps(&r->gpu_captures[i], range)) break;
        if (!i) return;
    }''')
 s=once(s,'''    if (sequence == UINT64_MAX) {
        for (i = r->active_gpu_captures;''','''    if (sequence == UINT64_MAX) {
        if (r->produced_scene) r->produced_lost_unknown = 1;
        for (i = r->active_gpu_captures;''')
 s=once(s,'''        uint64_t overwritten = sequence - r->capacity.records;
        for (i = r->active_gpu_captures;''','''        uint64_t overwritten = sequence - r->capacity.records;
        if (r->produced_scene && r->produced_begin <= overwritten) {
            if (!rc_registry_position_valid(entry->latest)) r->produced_lost_unknown = 1;
            else if (rc_registry_position_compare(entry->latest, r->produced_lost) > 0)
                r->produced_lost = entry->latest;
        }
        for (i = r->active_gpu_captures;''')
 s=once(s,'*entry = (GpuVisibility){range, producer};','*entry = (GpuVisibility){range, producer, latest};')
 s=once(s,'''static GpuCapture *gpu_capture_of''','''static RcRegistryPosition gpu_visibility_latest(RcRegistryPosition a, RcRegistryPosition b) {
    if (!rc_registry_position_valid(a) || !rc_registry_position_valid(b)) return (RcRegistryPosition){0};
    return rc_registry_position_compare(a, b) >= 0 ? a : b;
}

static int gpu_visibility_allocate(RcRegistry *r) {
    if (r->gpu_visibility) return 1;
    r->gpu_visibility = calloc(r->capacity.records, sizeof *r->gpu_visibility);
    return r->gpu_visibility != NULL;
}

static GpuCapture *gpu_capture_of''')
 a='''        GpuCapture *captures = calloc((size_t)r->capacity.scopes + 1, sizeof *captures);
        GpuVisibility *history = calloc(r->capacity.records, sizeof *history);
        if (!captures || !history) {
            free(captures); free(history); result = RC_REGISTRY_CAPACITY;
        } else {
            r->gpu_captures = captures;
            r->gpu_visibility = history;
        }'''
 s=once(s,a,'''        GpuCapture *captures = calloc((size_t)r->capacity.scopes + 1, sizeof *captures);
        if (!captures || !gpu_visibility_allocate(r)) {
            free(captures); result = RC_REGISTRY_CAPACITY;
        } else r->gpu_captures = captures;''')
 s=once(s,'        if (!r->active_gpu_captures) r->gpu_visible_sequence = 0;',
          '        if (!r->active_gpu_captures && !r->produced_scene) r->gpu_visible_sequence = 0;')
 s=once(s,'static int binding_interval_visit', '''RcRegistryResult rc_registry_produced_scene_begin(RcRegistry *r, uint64_t scene) {
    if (!r || !scene) return RC_REGISTRY_INVALID;
    lock_registry(r);
    RcRegistryResult result = RC_REGISTRY_OK;
    if (r->produced_scene) result = RC_REGISTRY_BUSY;
    else if (r->stats.fail_closed) result = RC_REGISTRY_BLOCKED;
    else if (r->gpu_visible_sequence == UINT64_MAX) result = RC_REGISTRY_EXHAUSTED;
    else if (!gpu_visibility_allocate(r)) result = RC_REGISTRY_CAPACITY;
    else {
        r->produced_scene = scene;
        r->produced_begin = r->gpu_visible_sequence;
    }
    unlock_registry(r);
    return result;
}

RcRegistryResult rc_registry_produced_scene_end(RcRegistry *r, uint64_t scene) {
    if (!r || !scene) return RC_REGISTRY_INVALID;
    lock_registry(r);
    if (r->produced_scene != scene) { unlock_registry(r); return RC_REGISTRY_STALE; }
    r->produced_scene = r->produced_begin = 0;
    r->produced_lost = (RcRegistryPosition){0};
    r->produced_lost_unknown = 0;
    if (!r->active_gpu_captures) r->gpu_visible_sequence = 0;
    unlock_registry(r);
    return RC_REGISTRY_OK;
}

typedef struct { RcRegistryPosition output, read; } ProducedRead;

static int produced_live_blocker(RcRegistry *r, uint32_t i, void *data) {
    const Writer *w = &r->writers[i];
    const ProducedRead *p = data;
    if (w->state == WRITE_PENDING && rc_registry_position_valid(w->position) &&
        rc_registry_position_compare(w->position, p->read) >= 0) return 0;
    if (w->guard || w->state == WRITE_HOLD || !rc_registry_position_valid(w->visibility_latest)) return 1;
    int order = rc_registry_position_compare(w->visibility_latest, p->output);
    return order > 0 || (!order && (w->kinds & ~(1u << RC_REGISTRY_BUFFER)));
}

RcRegistryResult rc_registry_read_produced_at(RcRegistry *r, const RcInterval *ranges, uint32_t count,
                                              RcRegistryPosition output, RcRegistryPosition read) {
    if (!r || !ranges || !count || !rc_registry_position_valid(output) || output.scene != read.scene ||
        rc_registry_position_compare(output, read) >= 0) return RC_REGISTRY_INVALID;
    for (uint32_t i = 0; i < count; i++)
        if (!rc_range_valid(ranges[i].range) || ranges[i].range.backing == RC_GUEST_COMPATIBILITY_BACKING)
            return RC_REGISTRY_INVALID;
    lock_registry(r);
    RcRegistryResult result = RC_REGISTRY_OK;
    ProducedRead position = {output, read};
    if (r->produced_scene != read.scene) result = RC_REGISTRY_STALE;
    else if (r->stats.fail_closed || !read_position_open(r, read)) result = RC_REGISTRY_BLOCKED;
    for (uint32_t i = 0; i < count && result == RC_REGISTRY_OK; i++)
        if (authority_overlaps(r, ranges[i].range, produced_live_blocker, &position)) result = RC_REGISTRY_BLOCKED;
    if (result == RC_REGISTRY_OK && (r->produced_lost_unknown || rc_registry_position_compare(r->produced_lost, output) > 0))
        result = RC_REGISTRY_CAPACITY;
    uint64_t sequence = r->gpu_visible_sequence;
    uint64_t floor = sequence > r->capacity.records ? sequence - r->capacity.records : 0;
    if (floor < r->produced_begin) floor = r->produced_begin;
    for (uint64_t i = floor; i < sequence && result == RC_REGISTRY_OK; i++) {
        const GpuVisibility *event = &r->gpu_visibility[i % r->capacity.records];
        if ((rc_registry_position_valid(event->latest) && rc_registry_position_compare(event->latest, output) <= 0) ||
            (rc_registry_position_valid(event->producer) && rc_registry_position_compare(event->producer, read) >= 0))
            continue;
        for (uint32_t j = 0; j < count; j++) if (rc_range_overlap(event->range, ranges[j].range)) {
            result = RC_REGISTRY_STALE;
            break;
        }
    }
    unlock_registry(r);
    return result;
}

static int binding_interval_visit''')
 s=once(s,'.visibility_position = position,','.visibility_position = position, .visibility_latest = position,')
 s=once(s,'gpu_visibility_note(r, range, w->visibility_position);','gpu_visibility_note(r, range, w->visibility_position, w->visibility_latest);')
 s=once(s,'        w->visibility_position = (RcRegistryPosition){0};','        w->visibility_position = w->visibility_latest = (RcRegistryPosition){0};')
 s=once(s,'if (w->unordered) w->visibility_position = (RcRegistryPosition){0};','if (w->unordered) w->visibility_position = w->visibility_latest = (RcRegistryPosition){0};')
 s=once(s,'w->visibility_position = gpu_visibility_earliest(w->visibility_position, other->visibility_position);','''w->visibility_position = gpu_visibility_earliest(w->visibility_position, other->visibility_position);
                w->visibility_latest = gpu_visibility_latest(w->visibility_latest, other->visibility_latest);''')
 s=once(s,'''                                RcRegistryPosition producer) {
    if (!r->active_gpu_captures) return;''','''                                RcRegistryPosition producer, RcRegistryPosition latest) {
    if (!r->active_gpu_captures && !r->produced_scene) return;''')
 s=once(s,'finish - begin}, producer);','finish - begin}, producer, latest);')
 s=once(s,'readback_visibility(r, target->interval, visible, visible_count, w->visibility_position);',
          'readback_visibility(r, target->interval, visible, visible_count, w->visibility_position, w->visibility_latest);')
 s=once(s,'gpu_visibility_note(r, completion->written[j], provenance[i].visibility_position);',
          'gpu_visibility_note(r, completion->written[j], provenance[i].visibility_position, provenance[i].visibility_latest);')
 s=once(s,'gpu_visibility_note(r, whole, provenance[i].visibility_position);',
          'gpu_visibility_note(r, whole, provenance[i].visibility_position, provenance[i].visibility_latest);')
 s=once(s,'old->visibility_position=(RcRegistryPosition){0};','old->visibility_position = old->visibility_latest = (RcRegistryPosition){0};')
 s=once(s,'begin, end - begin}, writer->visibility_position);','begin, end - begin}, writer->visibility_position, writer->visibility_latest);')
 s=once(s,'end - begin}, writer->visibility_position);','end - begin}, writer->visibility_position, writer->visibility_latest);')
 s=once(s,'.visibility_position = w->visibility_position,','.visibility_position = w->visibility_position, .visibility_latest = w->visibility_latest,')
 s=once(s,'if (r->active_gpu_captures) for (uint32_t j = 0; j < g.count; j++)',
          'if (r->active_gpu_captures || r->produced_scene) for (uint32_t j = 0; j < g.count; j++)')
 return s
edit('runtime/resource_core_registry.h',header)
edit('runtime/resource_core_registry.c',source)
(stage/'produced-registry.patch').write_bytes(''.join(patch).encode())
