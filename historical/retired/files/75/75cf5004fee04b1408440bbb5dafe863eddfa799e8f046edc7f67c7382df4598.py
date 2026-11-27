from pathlib import Path
from hashlib import sha256
from difflib import unified_diff
from collections import defaultdict
stage=Path('build/private-gpa-definite')
changes=defaultdict(list)
def edit(name,a,b): changes[name].append((a,b))
c='runtime/resource_core_registry.c';h='runtime/resource_core_registry.h'
edit(h,'''RcRegistryResult rc_registry_write_complete_extents(RcRegistry *, const RcRegistryWriteCompletion *, uint32_t count);''','''RcRegistryResult rc_registry_write_complete_extents(RcRegistry *, const RcRegistryWriteCompletion *, uint32_t count);
// Settle an already handed GPU address-table writer. Only the actual definitely stored canonical
// pieces have a native donor. Other affected pieces remain untyped and cannot overwrite a snapshot.
RcRegistryResult rc_registry_write_complete_gpa_projection(RcRegistry *, const RcRegistryWriteCompletion *,
    const RcRegistryBufferSpan *definite, uint32_t definite_count);''')
edit(c,'''static RcRegistryResult complete_extents_locked(RcRegistry *r, const RcRegistryWriteCompletion *completions,
                                                Writer *provenance, uint32_t count, int precise, int allow_guard) {''','''static void complete_visibility(RcRegistry *r, RcSourceRange range, const Writer *provenance,
                                const RcRegistryBufferSpan *definite, uint32_t count) {
    if (!count) {
        RcRegistryBufferLocation native = provenance->native_buffer;
        if (native.allocation) native.offset += range.offset - provenance->interval.range.offset;
        gpu_visibility_note_native(r, range, provenance->visibility_position, provenance->visibility_latest, native);
        return;
    }
    const uint64_t end = range.offset + range.size;
    for (uint64_t at = range.offset; at < end;) {
        uint64_t boundary = end;
        const RcRegistryBufferSpan *next = NULL;
        for (uint32_t i = 0; i < count; ++i) {
            RcSourceRange part = definite[i].interval.range;
            if (part.backing != range.backing || part.offset < at || part.offset >= boundary) continue;
            boundary = part.offset;
            next = &definite[i];
        }
        if (boundary > at) {
            gpu_visibility_note_native(r, (RcSourceRange){range.backing, at, boundary - at},
                provenance->visibility_position, provenance->visibility_latest, (RcRegistryBufferLocation){0});
        }
        if (next) {
            RcSourceRange part = next->interval.range;
            gpu_visibility_note_native(r, part, provenance->visibility_position, provenance->visibility_latest,
                                       next->native);
            boundary += part.size;
        }
        at = boundary;
    }
}

static RcRegistryResult complete_extents_locked(RcRegistry *r, const RcRegistryWriteCompletion *completions,
    Writer *provenance, uint32_t count, int precise, int allow_guard,
    const RcRegistryBufferSpan *definite, uint32_t definite_count) {''')
edit(c,'''                RcRegistryBufferLocation native = provenance[i].native_buffer;
                if (native.allocation) native.offset += completion->written[j].offset - whole.offset;
                gpu_visibility_note_native(r, completion->written[j], provenance[i].visibility_position,
                                           provenance[i].visibility_latest, native);''','''                complete_visibility(r, completion->written[j], &provenance[i], definite, definite_count);''')
edit(c,'''complete_extents_locked(r, &completion, &provenance, 1, precise, 0);''','''complete_extents_locked(r, &completion, &provenance, 1, precise, 0, NULL, 0);''')
edit(c,'''complete_extents_locked(r, completions, provenance, count, 1, 1);''','''complete_extents_locked(r, completions, provenance, count, 1, 1, NULL, 0);''')
edit(c,'''RcRegistryResult rc_registry_write_complete_ranges(RcRegistry *r, RcRegistryWrite ticket,''','''RcRegistryResult rc_registry_write_complete_gpa_projection(RcRegistry *r, const RcRegistryWriteCompletion *completion,
    const RcRegistryBufferSpan *definite, uint32_t count) {
    if (!r || !completion || !definite || !count || count > 128 || !completion->written ||
        !completion->written_count || completion->written_count > 128 ||
        completion->uncertain_count) return RC_REGISTRY_INVALID;
    for (uint32_t i = 0; i < completion->written_count; ++i) {
        if (!rc_range_valid(completion->written[i])) return RC_REGISTRY_INVALID;
        for (uint32_t j = 0; j < i; ++j)
            if (rc_range_overlap(completion->written[j], completion->written[i])) return RC_REGISTRY_INVALID;
    }
    for (uint32_t i = 0; i < count; ++i) {
        RcRegistryBufferSpan part = definite[i];
        if (!buffer_native_span_valid(part)) return RC_REGISTRY_INVALID;
        int contained = 0;
        for (uint32_t j = 0; j < completion->written_count; ++j)
            contained |= range_contains(completion->written[j], part.interval.range);
        if (!contained) return RC_REGISTRY_INVALID;
        for (uint32_t j = 0; j < i; ++j)
            if (rc_range_overlap(definite[j].interval.range, part.interval.range)) return RC_REGISTRY_INVALID;
    }
    lock_registry(r);
    Writer *w = writer_of(r, completion->ticket);
    RcRegistryResult result = RC_REGISTRY_STALE;
    if (w && w->state == WRITE_SUBMITTED && w->guard && w->kind == RC_REGISTRY_BUFFER &&
        w->diagnostic_guard_reason == RC_REGISTRY_GUARD_GPA_PROJECTION &&
        rc_registry_position_valid(w->position) && rc_registry_position_compare(w->position, r->handed) <= 0) {
        Writer provenance;
        result = complete_extents_locked(r, completion, &provenance, 1, 1, 1, definite, count);
    }
    unlock_registry(r);
    return result;
}
RcRegistryResult rc_registry_write_complete_ranges(RcRegistry *r, RcRegistryWrite ticket,''')
patch=[]
for name,items in changes.items():
    source=Path(name).read_bytes(); before=source.decode().replace('\r\n','\n'); after=before
    for a,b in items:
        assert after.count(a)==1,(name,a[:140],after.count(a));after=after.replace(a,b,1)
    path=stage/'edit'/name;path.parent.mkdir(parents=True,exist_ok=True)
    data=(after.replace('\n','\r\n') if b'\r\n' in source else after).encode();path.write_bytes(data)
    patch.extend(unified_diff(source.decode().splitlines(keepends=True),data.decode().splitlines(keepends=True),'a/'+name,'b/'+name))
p=stage/'registry-projection.patch';p.write_bytes(''.join(patch).encode());print(sha256(p.read_bytes()).hexdigest())
