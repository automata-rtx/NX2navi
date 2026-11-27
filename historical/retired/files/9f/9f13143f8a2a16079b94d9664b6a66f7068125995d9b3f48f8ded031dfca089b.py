from pathlib import Path
from hashlib import sha256
from difflib import unified_diff
import json
base=Path('build/private-native-image-relocate')
def txt(name): return (base/name).read_text(encoding='utf-8-sig').rstrip()
relocate=txt('body.txt')
validate='''static int native_image_relocation_witness(RcRegistry *r, uint32_t i, void *data) {
    const NativeImageRead *source = data;
    Writer *claim = &r->writers[i];
    const Writer *held = writer_of(r, source->binding.hold);
    return !claim->image_incomplete && rc_range_equal(claim->interval.range, held->interval.range) &&
        image_producer_affecting_projection(r, claim, source->output, source->binding) != NULL;
}

'''
relocate=relocate.replace('static RcRegistryResult native_image_relocation_current',validate+'static RcRegistryResult native_image_relocation_current',1)
relocate=relocate.replace('|| w->native_projected ||',
                          '|| !w->native_bound_whole || w->native_projected ||',1)
relocate=relocate.replace('''if (w->native_conflict || authority_overlaps(r, interval.range, native_image_read_blocker, &state))''',
'''if (w->native_conflict || authority_overlaps(r, interval.range, native_image_read_blocker, &state) ||
            (w->native_bound_whole != NATIVE_BOUND_COMPLETED &&
             !authority_overlaps(r, interval.range, native_image_relocation_witness, &state)))''',1)
whole='''int rc_registry_native_image_whole_written(RcRegistry *r, uint64_t image,
    const RcRegistryImageWriteExtent *holders, uint32_t count, RcRegistryPosition output) {
    if (!r || !image || !holders || !count || count > r->capacity.writers ||
        !rc_registry_position_valid(output) || !(output.ordinal & 1)) return 0;
    lock_registry(r);
    int exact = !r->stats.fail_closed && read_position_open(r, output);
    for (uint32_t i = 0; i < count && exact; ++i) {
        const RcRegistryImageWriteExtent *owner = &holders[i];
        Writer *w = writer_of(r, owner->hold);
        exact = native_projected_interval(owner->interval) &&
            native_image_hold_exact(r, w, owner->hold, image, &owner->interval) &&
            !w->native_projected && !w->native_conflict && !rc_registry_position_compare(w->native_output, output);
    }
    if (exact) for (uint32_t i = 0; i < count; ++i)
        writer_of(r, holders[i].hold)->native_bound_whole = NATIVE_BOUND_RECORDED;
    unlock_registry(r);
    return exact;
}

'''
changes={
'runtime/resource_core_registry.h':[
    ('// Retire only the matching image hold set',
'''// Mark only an actually emitted whole native-bound output whose meaningful writes cover every holder byte.
// This must run before command-effect release, while the original normalized output can settle its true fate.
int rc_registry_native_image_whole_written(RcRegistry *, uint64_t image,
    const RcRegistryImageWriteExtent *holders, uint32_t count, RcRegistryPosition output);
'''+txt('header.txt')+'\n// Retire only the matching image hold set'),
    ('''int rc_registry_image_producer_projection_abandon(RcRegistry *, RcRegistryWrite writer,''',
'''void rc_registry_image_producer_native_completed(RcRegistry *, RcRegistryWrite writer,
    RcRegistryPosition output, RcRegistryImageBinding);
int rc_registry_image_producer_projection_abandon(RcRegistry *, RcRegistryWrite writer,''')],
'runtime/resource_core_registry.c':[
    ('''} NativeImageProjection;
typedef struct {''',
'''} NativeImageProjection;
enum { NATIVE_BOUND_RECORDED = 1, NATIVE_BOUND_COMPLETED };
typedef struct {'''),
    ('''    uint8_t native_projected, native_unordered;''',
     '''    uint8_t native_projected, native_unordered, native_bound_whole;'''),
    ('''    r->native_image_outputs--;
    w->native_output = (RcRegistryPosition){0};''',
'''    r->native_image_outputs--;
    w->native_output = (RcRegistryPosition){0};
    w->native_bound_whole = 0;'''),
    ('''static ImageProducer *image_producer_affecting_projection(''',
'''static int native_bound_output(const Writer *held, RcRegistryImageBinding binding, RcRegistryPosition output) {
    return held && held->state == WRITE_HOLD && held->image == binding.image &&
        !held->image_forgotten && held->native_bound_whole && !rc_registry_position_compare(held->native_output, output);
}

static ImageProducer *image_producer_affecting_projection('''),
    ('''    return producer->projected || (held && held->native_projected) ? producer : NULL;''',
'''    return producer->projected || (held && held->native_projected) ||
        native_bound_output(held, binding, output) ? producer : NULL;'''),
    ('''int rc_registry_image_producer_projection_abandon(RcRegistry *r,''',
'''void rc_registry_image_producer_native_completed(RcRegistry *r, RcRegistryWrite ticket,
    RcRegistryPosition output, RcRegistryImageBinding binding) {
    if (!r) return;
    lock_registry(r);
    Writer *held = writer_of(r, binding.hold);
    Writer *claim = writer_of(r, ticket);
    if (native_bound_output(held, binding, output) && claim && !claim->image_incomplete &&
        rc_range_equal(held->interval.range, claim->interval.range) &&
        rc_registry_position_compare(output, r->handed) <= 0 &&
        image_producer_affecting_projection(r, claim, output, binding))
        held->native_bound_whole = NATIVE_BOUND_COMPLETED;
    unlock_registry(r);
}

int rc_registry_image_producer_projection_abandon(RcRegistry *r,'''),
    ('''    if (producer) {
        native_projection_drop(r, binding, output);
        producer->projected = 0;''',
'''    if (producer) {
        Writer *held = writer_of(r, binding.hold);
        if (native_bound_output(held, binding, output)) native_image_output_clear(r, held);
        native_projection_drop(r, binding, output);
        producer->projected = 0;'''),
    ('''typedef struct { RcSourceRange range; RcRegistryPosition read; } NativeImageOverlap;''',
whole+relocate+'\n\ntypedef struct { RcSourceRange range; RcRegistryPosition read; } NativeImageOverlap;''')],
'runtime/resource_command_effects.c':[
    ('''            if (!completed) for (EffectActual *a=c->actual;a;a=a->next) {
                if (a->recorded && a->owned && rc_registry_image_producer_projection_abandon(rc_registry_runtime(),
                        c->shared->ticket,e->position,(RcRegistryImageBinding){a->image,a->hold},may_have_executed) &&
                    may_have_executed) a->owned=0;
            }''',
'''            for (EffectActual *a=c->actual;a;a=a->next) {
                if (!a->recorded || !a->owned) continue;
                RcRegistryImageBinding image={a->image,a->hold};
                if (completed) rc_registry_image_producer_native_completed(rc_registry_runtime(),
                    c->shared->ticket,e->position,image);
                else if (rc_registry_image_producer_projection_abandon(rc_registry_runtime(),
                            c->shared->ticket,e->position,image,may_have_executed) &&
                         may_have_executed) a->owned=0;
            }''')]
}
digests={}
patch=[]
for name,edits in changes.items():
    source=Path(name).read_bytes()
    text=source.decode()
    change=text
    for anchor,substitute in edits:
        assert change.count(anchor)==1,(name,anchor)
        change=change.replace(anchor,substitute,1)
    path=base/'edit'/name
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_bytes(change.encode())
    digests[name]=[sha256(source).hexdigest(),sha256(path.read_bytes()).hexdigest()]
    patch.extend(unified_diff(text.splitlines(keepends=True),change.splitlines(keepends=True),'a/'+name,'b/'+name))
(base/'reviewed.patch').write_bytes(''.join(patch).encode())
digests['patch']=sha256((base/'reviewed.patch').read_bytes()).hexdigest()
(base/'hashes.json').write_text(json.dumps(digests,indent=2)+'\n')
print(json.dumps(digests,indent=2))
