from pathlib import Path
from hashlib import sha256
from difflib import unified_diff
import json
base=Path('build/private-buffer-producer')
def txt(name): return (base/name).read_text(encoding='utf-8-sig').rstrip()
changes={
'runtime/resource_core_registry.h':[
    ('RcRegistryResult rc_registry_gpu_capture_end(RcRegistry *, RcRegistryGpuCapture *);',
     'RcRegistryResult rc_registry_gpu_capture_end(RcRegistry *, RcRegistryGpuCapture *);\n\n'+txt('header.txt'))],
'runtime/resource_core_registry.c':[
    ('''    uint8_t buffer_phase;
    uint64_t phase_address, phase_mapping;''',
'''    uint8_t buffer_phase, native_buffer_conflict;
    uint64_t phase_address, phase_mapping;
    RcRegistryBufferLocation native_buffer;'''),
    ('typedef struct { RcSourceRange range; RcRegistryPosition producer, latest; } GpuVisibility;',
'''typedef struct {
    RcSourceRange range;
    RcRegistryPosition producer, latest;
    RcRegistryBufferLocation native_buffer;
} GpuVisibility;'''),
    ('''static void gpu_visibility_note(RcRegistry *r, RcSourceRange range, RcRegistryPosition producer,
                                RcRegistryPosition latest) {''',
'''static void gpu_visibility_note_native(RcRegistry *r, RcSourceRange range, RcRegistryPosition producer,
                                       RcRegistryPosition latest, RcRegistryBufferLocation native) {'''),
    ('''    *entry = (GpuVisibility){range, producer, latest};''',
'''    *entry = (GpuVisibility){range, producer, latest, native};'''),
    ('''static RcRegistryResult gpu_capture_reserve_locked(''',
'''static void gpu_visibility_note(RcRegistry *r, RcSourceRange range, RcRegistryPosition producer,
                                RcRegistryPosition latest) {
    gpu_visibility_note_native(r, range, producer, latest, (RcRegistryBufferLocation){0});
}

static RcRegistryResult gpu_capture_reserve_locked('''),
    ('RcRegistryResult rc_registry_gpu_capture_read_evidence(',txt('body.txt')+'\n\nRcRegistryResult rc_registry_gpu_capture_read_evidence('),
    ('''        w->interval.range = (RcSourceRange){old.backing, lo, hi - lo};
        w->interval.left''',
'''        w->interval.range = (RcSourceRange){old.backing, lo, hi - lo};
        w->native_buffer = (RcRegistryBufferLocation){0};
        w->native_buffer_conflict = 1;
        w->interval.left'''),
    ('''    w->buffer_phase = 0;
    w->phase_address = w->phase_mapping = 0;
    finish_writer_locked(r, index, 0, 1);''',
'''    w->buffer_phase = 0;
    w->phase_address = w->phase_mapping = 0;
    w->native_buffer = (RcRegistryBufferLocation){0};
    finish_writer_locked(r, index, 0, 1);'''),
    ('''        gpu_visibility_note(r, range, w->visibility_position, w->visibility_latest);
        free_writer(r, index);''',
'''        gpu_visibility_note_native(r, range, w->visibility_position, w->visibility_latest, w->native_buffer);
        free_writer(r, index);'''),
    ('''                w->visibility_position = gpu_visibility_earliest(w->visibility_position, other->visibility_position);
                w->visibility_latest''',
'''                // The compact foreign summary may combine different earlier writes. It cannot name one native source.
                w->native_buffer = (RcRegistryBufferLocation){0};
                w->visibility_position = gpu_visibility_earliest(w->visibility_position, other->visibility_position);
                w->visibility_latest'''),
    ('''    r->writers[i].interval = (Interval){.range = range, .order = id, .priority = mixed(id)};
    r->writers[i].free_next = 0;''',
'''    r->writers[i].interval = (Interval){.range = range, .order = id, .priority = mixed(id)};
    if (original->native_buffer.allocation)
        r->writers[i].native_buffer.offset += range.offset - original->interval.range.offset;
    r->writers[i].free_next = 0;'''),
    ('''                gpu_visibility_note(r, completion->written[j], provenance[i].visibility_position, provenance[i].visibility_latest);''',
'''                RcRegistryBufferLocation native = provenance[i].native_buffer;
                if (native.allocation) native.offset += completion->written[j].offset - whole.offset;
                gpu_visibility_note_native(r, completion->written[j], provenance[i].visibility_position,
                                           provenance[i].visibility_latest, native);'''),
    ('''        RcSourceRange old = w->interval.range;
        uint64_t old_end = old.offset + old.size;
        r->authority.root = erase_node(&r->authority, r->authority.root, i);
        if (old.offset < range.offset && old_end > end) {''',
'''        RcSourceRange old = w->interval.range;
        uint64_t old_end = old.offset + old.size;
        RcRegistryBufferLocation location = w->native_buffer;
        if (location.allocation && end > old.offset && end < old_end) location.offset += end - old.offset;
        r->authority.root = erase_node(&r->authority, r->authority.root, i);
        if (old.offset < range.offset && old_end > end) {'''),
    ('''                .visibility_position = w->visibility_position, .visibility_latest = w->visibility_latest,
                .state = WRITE_FOREIGN, .kind = w->kind, .unordered = w->unordered, .kinds = w->kinds,''',
'''                .visibility_position = w->visibility_position, .visibility_latest = w->visibility_latest,
                .native_buffer = location,
                .state = WRITE_FOREIGN, .kind = w->kind, .unordered = w->unordered, .kinds = w->kinds,'''),
    ('''        else w->interval.range = (RcSourceRange){old.backing, end, old_end - end};
        w->interval.left = w->interval.right = 0;''',
'''        else {
            w->interval.range = (RcSourceRange){old.backing, end, old_end - end};
            w->native_buffer = location;
        }
        w->interval.left = w->interval.right = 0;'''),
    ('''            gpu_visibility_note(r, whole, provenance[i].visibility_position, provenance[i].visibility_latest);''',
'''            gpu_visibility_note_native(r, whole, provenance[i].visibility_position,
                                       provenance[i].visibility_latest, provenance[i].native_buffer);''')]
}
digests={}
patch=[]
for name,edits in changes.items():
    source=Path(name).read_bytes()
    text=source.decode()
    change=text
    for anchor,substitute in edits:
        if anchor.startswith('static RcRegistryResult gpu_capture_reserve_locked(') and anchor not in change:
            anchor='RcRegistryResult rc_registry_gpu_capture_reserve('
            substitute=substitute.replace('static RcRegistryResult gpu_capture_reserve_locked(',anchor)
        assert change.count(anchor)==1,(name,anchor)
        change=change.replace(anchor,substitute,1)
    path=base/'edit'/name
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_bytes(change.encode())
    digests[name]=[sha256(source).hexdigest(),sha256(path.read_bytes()).hexdigest()]
    patch.extend(unified_diff(text.splitlines(keepends=True),change.splitlines(keepends=True),'a/'+name,'b/'+name))
(base/'registry.patch').write_bytes(''.join(patch).encode())
digests['patch']=sha256((base/'registry.patch').read_bytes()).hexdigest()
(base/'hashes.json').write_text(json.dumps(digests,indent=2)+'\n')
print(json.dumps(digests,indent=2))
