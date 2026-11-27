
from difflib import unified_diff
from pathlib import Path

root=Path('build/private-native-image-retirement')
patch=''
def replace(s,a,b):
    assert s.count(a)==1,a
    return s.replace(a,b,1)
def stage(path,fn):
    global patch
    old=Path(path).read_text(encoding='utf-8')
    s=fn(old)
    p=root/path
    p.parent.mkdir(parents=True,exist_ok=True)
    p.write_text(s,encoding='utf-8',newline='\n')
    patch+=''.join(unified_diff(old.splitlines(keepends=True),s.splitlines(keepends=True),'a/'+path,'b/'+path))

def header(s):
    return replace(s,'''// Report actual ordered writes to an independently placed image. Each owner is a live typed hold; its''',
'''// Optional maximum authored geometry for an independently placed, representable image. The adapter
// supplies all meaningful texel spans for the immutable allocation and recipe (sorted, nonoverlapping,
// backing-relative, clipped to each exact normalized hold). An empty span list certifies an extent of
// padding only. This grants no present or future data, visibility, or ordering. On capacity refusal the
// old conservative whole-hold authority remains. Repeat with an identical shape is allocation-free.
RcRegistryResult rc_registry_native_image_possible(RcRegistry *, uint64_t image,
    const RcRegistryNativeImageWrite *layouts, uint32_t count);
// Atomically consume an exact independent hold vector after its meaningful bytes are superseded
// by positively completed owners. Unwritten gaps add no obligation. Refusal does not change custody.
RcRegistryResult rc_registry_native_image_discard_superseded(RcRegistry *, uint64_t image,
    const RcRegistryWrite *holds, uint32_t count);
// Report actual ordered writes to an independently placed image. Each owner is a live typed hold; its''')

def source(s):
    s=replace(s,'''    ForeignCoverage *foreign_coverage;
    uint64_t foreign_address;''','''    ForeignCoverage *foreign_coverage, *image_possible;
    uint64_t foreign_address;
    uint8_t image_possible_known;''')
    s=replace(s,'''        foreign_coverage_release(r, r->writers[i].foreign_coverage);''','''        foreign_coverage_release(r, r->writers[i].foreign_coverage);
        foreign_coverage_release(r, r->writers[i].image_possible);''')
    s=replace(s,'''    foreign_coverage_release(r, w->foreign_coverage);
    --*writer_state_count(r, w->state);''','''    foreign_coverage_release(r, w->foreign_coverage);
    foreign_coverage_release(r, w->image_possible);
    --*writer_state_count(r, w->state);''')
    s=replace(s,'''    original.foreign_coverage = NULL;
    original.foreign_address = 0;''','''    original.foreign_coverage = NULL;
    original.image_possible = NULL;
    original.image_possible_known = 0;
    original.foreign_address = 0;''')
    at=s.index('typedef struct { RcRegistryPosition output; RcRegistryImageBinding binding; int matched; } NativeImageAssociation;')
    s=s[:at]+'''static int native_possible_equal(const Writer *w, const RcRegistryNativeImageWrite *layout) {
    const ForeignCoverage *known = w->image_possible;
    if ((known ? known->count : 0) != layout->written_count) return 0;
    for (uint32_t i = 0; i < layout->written_count; ++i) {
        const RcSourceRange span = layout->written[i];
        uint64_t address = w->image_address + (span.offset - w->interval.range.offset);
        if (known->spans[i].begin != address || known->spans[i].end != address + span.size) return 0;
    }
    return 1;
}

RcRegistryResult rc_registry_native_image_possible(RcRegistry *r, uint64_t image,
    const RcRegistryNativeImageWrite *layouts, uint32_t count) {
    if (!r || !image || !layouts || !count || count > r->capacity.writers) return RC_REGISTRY_INVALID;
    lock_registry(r);
    RcRegistryResult result = r->stats.fail_closed ? RC_REGISTRY_STALE : RC_REGISTRY_OK;
    int install = 0;
    for (uint32_t i = 0; result == RC_REGISTRY_OK && i < count; ++i) {
        const RcRegistryNativeImageWrite *layout = &layouts[i];
        RcInterval interval = layout->owner.interval;
        Writer *w = writer_of(r, layout->owner.hold);
        if (!native_image_hold_exact(r, w, layout->owner.hold, image, &interval)) result = RC_REGISTRY_STALE;
        else if (w->native_unordered || rc_registry_position_valid(w->native_output)) result = RC_REGISTRY_UNSUPPORTED;
        else if (!native_projected_interval(interval) || (layout->written_count && !layout->written))
            result = RC_REGISTRY_INVALID;
        if (result != RC_REGISTRY_OK) break;
        for (uint32_t j = 0; j < i; ++j)
            if (layouts[j].owner.hold.index == layout->owner.hold.index) result = RC_REGISTRY_INVALID;
        uint64_t prior_end = interval.range.offset;
        uint64_t end = prior_end + interval.range.size;
        for (uint32_t j = 0; result == RC_REGISTRY_OK && j < layout->written_count; ++j) {
            RcSourceRange span = layout->written[j];
            if (!rc_range_valid(span) || span.backing != interval.range.backing ||
                span.offset < prior_end || span.offset + span.size > end) result = RC_REGISTRY_INVALID;
            else prior_end = span.offset + span.size;
        }
        if (result == RC_REGISTRY_OK && w->image_possible_known && !native_possible_equal(w, layout))
            result = RC_REGISTRY_STALE;
        for (const NativeImageProjection *p = w->native_projection; result == RC_REGISTRY_OK && p; p = p->next) {
            uint32_t next = 0;
            for (uint32_t j = 0; result == RC_REGISTRY_OK && j < p->count; ++j) {
                uint64_t begin = p->spans[j].begin, end = p->spans[j].end;
                while (next < layout->written_count &&
                       layout->written[next].offset + layout->written[next].size <= begin) next++;
                for (uint32_t k = next; k < layout->written_count && layout->written[k].offset <= begin; ++k) {
                    const RcSourceRange part = layout->written[k];
                    begin = part.offset + part.size;
                    if (begin >= end) break;
                }
                if (begin < end) result = RC_REGISTRY_STALE;
            }
        }
        install |= !w->image_possible_known;
    }
    ForeignCoverage *local[4] = {0}, **staged = local;
    if (result == RC_REGISTRY_OK && install) {
        if (count > sizeof local / sizeof *local) staged = calloc(count, sizeof *staged);
        if (!staged) result = RC_REGISTRY_CAPACITY;
        for (uint32_t i = 0; result == RC_REGISTRY_OK && i < count; ++i) {
            const RcRegistryNativeImageWrite *layout = &layouts[i];
            Writer *w = writer_of(r, layout->owner.hold);
            if (w->image_possible_known || !layout->written_count) continue;
            ForeignCoverage *shape = foreign_coverage_alloc(r, layout->written_count);
            if (!shape) { result = RC_REGISTRY_CAPACITY; break; }
            staged[i] = shape;
            for (uint32_t j = 0; j < shape->count; ++j) {
                const RcSourceRange span = layout->written[j];
                const uint64_t address = w->image_address + (span.offset - w->interval.range.offset);
                shape->spans[j] = (ForeignSpan){.begin = address, .end = address + span.size};
            }
        }
        for (uint32_t i = 0; staged && i < count; ++i) {
            Writer *w = writer_of(r, layouts[i].owner.hold);
            if (result == RC_REGISTRY_OK && !w->image_possible_known) {
                w->image_possible = staged[i];
                w->image_possible_known = 1;
            } else foreign_coverage_release(r, staged[i]);
        }
        if (staged != local) free(staged);
    }
    unlock_registry(r);
    return result;
}

static int native_possible_covers(const Writer *w, RcSourceRange range) {
    if (!w->image_possible_known) return 1;
    const ForeignCoverage *shape = w->image_possible;
    if (!shape) return 0;
    uint64_t at = w->image_address + (range.offset - w->interval.range.offset);
    const uint64_t end = at + range.size;
    for (uint32_t i = foreign_span_first(shape, at); i < shape->count; ++i) {
        ForeignSpan span = shape->spans[i];
        if (span.begin > at) return 0;
        if (span.end >= end) return 1;
        at = span.end;
    }
    return 0;
}

static void native_possible_revoke(RcRegistry *r, Writer *w) {
    foreign_coverage_release(r, w->image_possible);
    w->image_possible = NULL;
    w->image_possible_known = 0;
}

'''+s[at:]
    s=replace(s,'''            prior_end = range.offset + range.size;
        }
    }
    return RC_REGISTRY_OK;
}

static RcRegistryResult native_image_write_fragments''','''            if (!bound && !native_possible_covers(w, range)) {
                // The adapter already recorded the operation. A contradictory actual write may not
                // use the old geometry as an exclusion proof when this physical image retires.
                native_possible_revoke(r, w);
                return RC_REGISTRY_INVALID;
            }
            prior_end = range.offset + range.size;
        }
    }
    return RC_REGISTRY_OK;
}

static RcRegistryResult native_image_write_fragments''')
    s=replace(s,'''static void native_projection_retirement_order(RcRegistry *r, Writer *w) {
    if (w->state != WRITE_HOLD || (!w->native_projected && !w->native_ordered_effect) || w->native_unordered) return;''',
'''static int native_projection_retirement_order(RcRegistry *r, Writer *w) {
    if (w->state != WRITE_HOLD || (!w->native_projected && !w->native_ordered_effect) || w->native_unordered) return 0;''')
    s=replace(s,'''if (!p->confirmed || p->physically_bound || rc_registry_position_compare(p->output, r->handed) > 0) return;
        if (!rc_registry_position_valid(first)''','''if (!p->confirmed || p->physically_bound || rc_registry_position_compare(p->output, r->handed) > 0) return 0;
        if (!rc_registry_position_valid(first)''')
    s=replace(s,'''        rc_registry_position_compare(last, r->handed) > 0) return;
    // The retained physical image is going away''','''        rc_registry_position_compare(last, r->handed) > 0) return 0;
    // The retained physical image is going away''')
    s=replace(s,'''    w->submission = last.scene;
}

static void finish_writer_locked(RcRegistry *r, uint32_t index, int cpu_visible, int notify) {
    Writer *w = &r->writers[index];
    if (!cpu_visible && (w->native_projection || w->native_ordered_effect)) native_projection_retirement_order(r, w);''',
'''    w->submission = last.scene;
    return 1;
}

static int native_possible_retirement(const Writer *w) {
    return w->image_possible_known && !w->native_unordered && !rc_registry_position_valid(w->native_output);
}

static void finish_writer_locked(RcRegistry *r, uint32_t index, int cpu_visible, int notify) {
    Writer *w = &r->writers[index];
    const int ordered_image = !cpu_visible && (w->native_projection || w->native_ordered_effect) &&
        native_projection_retirement_order(r, w);
    if (ordered_image && native_possible_retirement(w) && !w->foreign_coverage) {
        // An independently placed image cannot write its guest-layout padding. Lose the physical
        // receipt without making those raw bytes foreign or publishing any new CPU-visible data.
        if (!w->image_possible) {
            if (notify) invalidate(r, w->interval.range);
            free_writer(r, index);
            return;
        }
        w->foreign_coverage = w->image_possible;
        w->foreign_address = w->image_address;
        w->image_possible = NULL;
    }
    native_possible_revoke(r, w);''')
    a=s.index('RcRegistryResult rc_registry_image_hold_readback(')
    s=s[:a]+'''// Intersect the actual readback complement with the independently placed image's possible bytes.
static uint32_t readback_possible_gaps(const ForeignCoverage *possible, const ForeignCoverage *gaps,
                                      ForeignSpan *out) {
    uint32_t count = 0;
    if (!possible || !gaps) return count;
    uint32_t i = 0, j = foreign_span_first(gaps, possible->spans[0].begin);
    while (i < possible->count && j < gaps->count) {
        ForeignSpan a = possible->spans[i], b = gaps->spans[j];
        uint64_t lo = a.begin > b.begin ? a.begin : b.begin;
        uint64_t hi = a.end < b.end ? a.end : b.end;
        if (lo < hi) {
            if (out) out[count] = (ForeignSpan){.begin = lo, .end = hi};
            count++;
        }
        if (a.end <= b.end) i++;
        if (b.end <= a.end) j++;
    }
    return count;
}

'''+s[a:]
    s=replace(s,'''            uint32_t first = coverage ? foreign_span_first(coverage, target->interval.address) : 0;
            if (coverage && first < coverage->count &&
                coverage->spans[first].begin < target->interval.address + target->interval.range.size) {
                coverage->refs++;
                w->foreign_coverage = coverage;
                w->foreign_address = target->interval.address;
                finish_writer_locked(r, index, 0, 0);
            } else free_writer(r, index);''',
'''            uint32_t first = coverage ? foreign_span_first(coverage, target->interval.address) : 0;
            if (coverage && first < coverage->count &&
                coverage->spans[first].begin < target->interval.address + target->interval.range.size) {
                ForeignCoverage *remaining = coverage;
                if (native_possible_retirement(w) && native_projection_retirement_order(r, w)) {
                    uint32_t wanted = readback_possible_gaps(w->image_possible, coverage, NULL);
                    if (!wanted) { free_writer(r, index); continue; }
                    ForeignCoverage *clipped = foreign_coverage_alloc(r, wanted);
                    if (clipped) {
                        readback_possible_gaps(w->image_possible, coverage, clipped->spans);
                        remaining = clipped;
                    }
                }
                if (remaining == coverage) coverage->refs++;
                w->foreign_coverage = remaining;
                w->foreign_address = target->interval.address;
                finish_writer_locked(r, index, 0, 0);
            } else free_writer(r, index);''')

    s=replace(s,'''    uint8_t confirmed, physically_bound;
    NativeImageSpan spans[];''','''    uint8_t confirmed, physically_bound, completed;
    NativeImageSpan spans[];''')
    s=replace(s,'''    RcRegistryPosition native_unprojected, native_unprojected_latest;''','''    RcRegistryPosition native_unprojected, native_unprojected_latest, native_retire_uncertain;''')
    s=replace(s,'''typedef struct { RcSourceRange range; RcRegistryPosition through; const Writer *except; } NativeProjectionChange;''','''typedef struct {
    RcSourceRange range;
    RcRegistryPosition through;
    const Writer *except;
    int uncertain;
} NativeProjectionChange;''')
    s=replace(s,'''        if ((!rc_registry_position_valid(change->through) ||
             rc_registry_position_compare(projection->output, change->through) <= 0) &&
            !native_projection_trim(r, w, at, change->range)) continue;''',
'''        if (!rc_registry_position_valid(change->through) ||
            rc_registry_position_compare(projection->output, change->through) <= 0) {
            if (change->uncertain && rc_registry_position_compare(projection->output, w->native_retire_uncertain) > 0) {
                uint32_t first = native_projection_first(projection, change->range.offset);
                if (first < projection->count && projection->spans[first].begin < change->range.offset + change->range.size)
                    w->native_retire_uncertain = projection->output;
            }
            if (!native_projection_trim(r, w, at, change->range)) continue;
        }''')
    s=replace(s,'''const Writer *except) {
    if (r->native_projection_spans && range.backing != RC_GUEST_COMPATIBILITY_BACKING) {
        NativeProjectionChange change = {range, through, except};''','''const Writer *except, int uncertain) {
    if (r->native_projection_spans && range.backing != RC_GUEST_COMPATIBILITY_BACKING) {
        NativeProjectionChange change = {range, through, except, uncertain};''')
    s=replace(s,'native_projection_invalidate(r, written, p->output, w);','native_projection_invalidate(r, written, p->output, w, !p->completed);')
    s=replace(s,'native_projection_invalidate(r, w->interval.range, p->position, NULL);','native_projection_invalidate(r, w->interval.range, p->position, NULL, 1);')
    s=replace(s,'native_projection_invalidate(r, writer->interval.range, output, NULL);','native_projection_invalidate(r, writer->interval.range, output, NULL, 1);')
    s=replace(s,'native_projection_invalidate(r, range, (RcRegistryPosition){0}, NULL);','native_projection_invalidate(r, range, (RcRegistryPosition){0}, NULL, 1);')
    s=replace(s,'native_projection_invalidate(r, range, latest, NULL);','native_projection_invalidate(r, range, latest, NULL, !native.allocation);')
    s=replace(s,'''        if (producer && !producer->projected && held->native_ordered_effect)
            native_projection_unproved(held, output);''',
'''        if (producer && producer->projected) {
            for (NativeImageProjection *p = held->native_projection; p; p = p->next)
                if (p->confirmed && !rc_registry_position_compare(p->output, output)) {
                    p->completed = 1;
                    break;
                }
        } else if (producer && held->native_ordered_effect) native_projection_unproved(held, output);''')
    s=replace(s,'''        if (may_have_executed) {
            producer->unknown = 1;
            native_projection_invalidate''','''        if (may_have_executed) {
            producer->unknown = 1;
            if (held) native_projection_unproved(held, output);
            native_projection_invalidate''')
    s=replace(s,'''    // Only an actually handed successor can discard an older part of the same physical provider.
    NativeImageProjection *latest = w->native_projection;
    while (latest && (!latest->confirmed || rc_registry_position_compare(latest->output, r->handed) > 0))''',
'''    // Only a completed successor can discard an older part of the same physical provider.
    NativeImageProjection *latest = w->native_projection;
    while (latest && (!latest->confirmed || !latest->completed || rc_registry_position_compare(latest->output, r->handed) > 0))''')
    s=replace(s,'''    int inclusive, ambiguous, bound_snapshot, buffer_conflict, use_buffer;''',
'''    int inclusive, ambiguous, bound_snapshot, buffer_conflict, use_buffer, completed_only;''')
    s=replace(s,'''static RcRegistryPosition native_snapshot_buffer_output(const RcRegistry *r, const Writer *w, RcRegistryPosition read) {''',
'''static RcRegistryPosition native_snapshot_buffer_output(const RcRegistry *r, const Writer *w, RcRegistryPosition read,
                                                          int inclusive) {''')
    s=replace(s,'''    if (!rc_registry_position_valid(output) || rc_registry_position_compare(output, read) >= 0 ||
        (w->state == WRITE_FOREIGN && rc_registry_position_compare(w->visibility_position, output)) ||''',
'''    int order = rc_registry_position_compare(output, read);
    if (!rc_registry_position_valid(output) || order > 0 || (!inclusive && !order) ||
        (w->state == WRITE_FOREIGN && rc_registry_position_compare(w->visibility_position, output)) ||''')
    s=s.replace('native_snapshot_buffer_output(r, w, slice->read)', 'native_snapshot_buffer_output(r, w, slice->read, slice->inclusive)')
    s=replace(s,'''    if (!slice->baseline) return;
    RcRegistryPosition output''','''    if (slice->completed_only) {
        if (w->state != WRITE_FOREIGN || !(w->diagnostic_flags & RC_REGISTRY_DIAG_COMPLETED)) return;
    } else if (!slice->baseline) return;
    RcRegistryPosition output''')
    s=replace(s,'''    const int mismatch = !buffer_native_equal(slice->buffer, actual);''',
'''    const int mismatch = !slice->completed_only && !buffer_native_equal(slice->buffer, actual);''')
    s=replace(s,'''        if (!native_slice_includes(slice, p->output)) continue;
        uint32_t at = native_projection_first''','''        if (!native_slice_includes(slice, p->output) || (slice->completed_only && (!p->completed || !p->confirmed))) continue;
        uint32_t at = native_projection_first''')
    at=s.index('RcRegistryResult rc_registry_image_hold_release_extents(')
    s=s[:at]+'''typedef struct { RcRegistryImageBinding binding; } NativeImageDiscard;

static int native_discard_unsettled(RcRegistry *r, uint32_t i, void *opaque) {
    const NativeImageDiscard *discard = opaque;
    const Writer *claim = &r->writers[i];
    if (claim->state != WRITE_PENDING || claim->kind != RC_REGISTRY_IMAGE) return 0;
    if (claim->image_incomplete) return 1;
    for (uint32_t j = 0; j < claim->image_count; ++j) {
        const ImageProducer *producer = &claim->image_positions[j];
        if (producer->unresolved ||
            (producer->active && image_binding_equal(producer->image, discard->binding))) return 1;
    }
    return 0;
}

static int native_discard_replaced(RcRegistry *r, const Writer *w, uint64_t begin, uint64_t end,
                                    RcRegistryPosition through) {
    while (begin < end) {
        NativeImageSlice slice = {
            .range = {w->interval.range.backing, begin, end - begin}, .read = r->handed,
            .end = end, .inclusive = 1, .completed_only = 1
        };
        authority_overlaps(r, slice.range, native_projection_select, &slice);
        const NativeImageProjection *winner = slice.winner;
        const Writer *replacement = winner ? writer_of(r, slice.binding.hold) : NULL;
        int replacement_live = replacement && replacement->image != w->image && !replacement->image_forgotten &&
            !slice.ambiguous && (!winner->physically_bound || (!replacement->native_conflict &&
            native_bound_output(replacement, slice.binding, winner->output)));
        if (rc_registry_position_compare(slice.buffer_output, through) <= 0 &&
            (!replacement_live || rc_registry_position_compare(winner->output, through) <= 0)) return 0;
        begin = slice.end;
    }
    return 1;
}

static int native_discard_current(RcRegistry *r, const Writer *w, RcRegistryImageBinding binding) {
    NativeImageDiscard discard = {binding};
    if (authority_overlaps(r, w->interval.range, native_discard_unsettled, &discard)) return 0;
    RcRegistryPosition uncertain = w->native_unprojected_latest;
    if (rc_registry_position_compare(w->native_retire_uncertain, uncertain) > 0) uncertain = w->native_retire_uncertain;
    const ForeignCoverage *possible = w->image_possible;
    if (possible && !w->native_ordered_effect && !w->native_projected) return 0;
    // A known or possible producer stays in physical custody over the entire part that may need it.
    if (possible && rc_registry_position_valid(uncertain)) {
        for (uint32_t i = 0; i < possible->count; ++i) {
            const ForeignSpan span = possible->spans[i];
            uint64_t begin = w->interval.range.offset + (span.begin - w->image_address);
            if (!native_discard_replaced(r, w, begin, begin + span.end - span.begin, uncertain)) return 0;
        }
    }
    for (const NativeImageProjection *p = w->native_projection; p; p = p->next) {
        if (!p->confirmed || !p->completed || p->physically_bound ||
            rc_registry_position_compare(p->output, r->handed) > 0) return 0;
        for (uint32_t i = 0; i < p->count; ++i)
            if (!native_discard_replaced(r, w, p->spans[i].begin, p->spans[i].end, p->output)) return 0;
    }
    return 1;
}

RcRegistryResult rc_registry_native_image_discard_superseded(RcRegistry *r, uint64_t image,
    const RcRegistryWrite *holds, uint32_t count) {
    if (!r || !image || !holds || !count || count > r->capacity.writers) return RC_REGISTRY_INVALID;
    lock_registry(r);
    RcRegistryResult result = r->stats.fail_closed ? RC_REGISTRY_STALE : RC_REGISTRY_OK;
    for (uint32_t i = 0; result == RC_REGISTRY_OK && i < count; ++i) {
        Writer *w = writer_of(r, holds[i]);
        if (!w || w->state != WRITE_HOLD || w->image != image || w->image_forgotten)
            result = RC_REGISTRY_STALE;
        else if (!w->image_possible_known || w->native_unordered || rc_registry_position_valid(w->native_output))
            result = RC_REGISTRY_UNSUPPORTED;
        if (result != RC_REGISTRY_OK) break;
        for (uint32_t j = 0; j < i; ++j)
            if (holds[j].index == holds[i].index) result = RC_REGISTRY_INVALID;
        if (result == RC_REGISTRY_OK && !native_discard_current(r, w, (RcRegistryImageBinding){image, holds[i]}))
            result = RC_REGISTRY_BLOCKED;
    }
    if (result == RC_REGISTRY_OK) for (uint32_t i = 0; i < count; ++i) {
        invalidate(r, r->writers[holds[i].index].interval.range);
        free_writer(r, holds[i].index);
    }
    unlock_registry(r);
    return result;
}

'''+s[at:]
    return s

def fixture(s):
    at=s.index('int main(void) {')
    s=s[:at]+'''static void retired_image_stays_a_provider_until_completed_supersession(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){32, 24, 4});
    assert(r);
    const RcInterval placement = interval(9, 0, 64, 0x1000, 17);
    const RcInterval received = interval(9, 0, 64, 0x2000, 23);
    const RcInterval right = interval(9, 24, 16, 0x5018, 90);
    const RcRegistryBufferSpan buffer = {right, {100, 0, 536}};
    const RcSourceRange possible[] = {{9, 0, 16}, {9, 24, 16}, {9, 48, 8}};
    const RcRegistryImageWriteExtent old = hold(r, 100, placement), newer = hold(r, 200, received);
    const RcRegistryNativeImageWrite shape = {old, possible, 3};
    const RcRegistryImageBinding a = {100, old.hold}, b = {200, newer.hold};
    const RcRegistryWrite first = declare_image(r, placement, at(3)), left = declare_image(r, received, at(5));
    RcRegistryWrite neither, copy;
    OK(rc_registry_write_begin_at(r, right.range, RC_REGISTRY_BUFFER, at(7), &neither));
    OK(rc_registry_write_begin_at(r, right.range, RC_REGISTRY_BUFFER, at(9), &copy));
    OK(rc_registry_declare_through(r, at(14)));
    OK(rc_registry_native_image_possible(r, 100, &shape, 1));
    publish(r, 100, old, possible, 2, at(3));
    record(r, first, 100, old, at(3));
    publish(r, 200, newer, possible, 1, at(5));
    record(r, left, 200, newer, at(5));
    OK(rc_registry_buffer_access_record(r, neither, buffer, at(7)));
    OK(rc_registry_buffer_write_record(r, copy, buffer, at(9)));
    // Releasing descriptor residency does not relinquish the positively authored physical version.
    OK(rc_registry_handoff_through(r, at(3)));
    rc_registry_image_producer_native_completed(r, first, at(3), a);
    OK(rc_registry_write_cancel(r, first));
    assert(rc_registry_native_image_discard_superseded(r, 100, &old.hold, 1) == RC_REGISTRY_BLOCKED);
    RcRegistryNativeImageFragment selected;
    uint32_t count;
    OK(rc_registry_native_image_fragments(r, &right, 1, at(4), &selected, 1, &count));
    expect_fragment(selected, 0, 100, old.hold, interval(9, 24, 16, 0x1018, 17), at(3));

    OK(rc_registry_handoff_through(r, at(7)));
    assert(rc_registry_native_image_discard_superseded(r, 100, &old.hold, 1) == RC_REGISTRY_BLOCKED);
    rc_registry_image_producer_native_completed(r, left, at(5), b);
    OK(rc_registry_write_cancel(r, left));
    OK(rc_registry_write_abandon(r, neither, 1));
    assert(rc_registry_native_image_discard_superseded(r, 100, &old.hold, 1) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_handoff_through(r, at(9)));
    OK(rc_registry_write_submit(r, copy, 1));
    assert(rc_registry_native_image_discard_superseded(r, 100, &old.hold, 1) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_complete(r, copy, 0));
    OK(rc_registry_native_image_discard_superseded(r, 100, &old.hold, 1));
    assert(!rc_registry_image_binding_current(r, a));
    assert(rc_registry_native_image_discard_superseded(r, 100, &old.hold, 1) == RC_REGISTRY_STALE);
    // No fictitious new writes were required in the third region, which this image never authored.
    const RcInterval never_written = interval(9, 48, 8, 0x5030, 90);
    const RcRegistryBufferSpan baseline = {never_written, {100, 0, 560}};
    RcRegistryNativeImageSnapshotFragment untouched;
    OK(rc_registry_native_image_snapshot_mixed(r, &never_written, 1, &baseline, 1, at(10), &untouched, 1, &count, NULL));
    assert(count == 1 && untouched.baseline == 0 && !untouched.fragment.binding.image);
    rc_registry_destroy(r);
}

static void independent_footprint_admission_is_atomic(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){1, 12, 2});
    assert(r);
    RcRegistryImageWriteExtent first = hold(r, 100, interval(9, 0, 64, 0x1000, 17));
    RcRegistryImageWriteExtent second = hold(r, 100, interval(9, 64, 64, 0x1040, 17));
    RcSourceRange spans[32];
    for (unsigned i = 0; i < 32; ++i) spans[i] = (RcSourceRange){9, 64 + i * 2, 1};
    const RcSourceRange written = {9, 0, 16};
    RcRegistryNativeImageWrite shapes[] = {{first, &written, 1}, {second, spans, 32}};
    assert(rc_registry_native_image_possible(r, 100, shapes, 2) == RC_REGISTRY_CAPACITY);
    assert(!r->foreign_span_count && !writer_of(r, first.hold)->image_possible_known &&
           !writer_of(r, second.hold)->image_possible_known);
    shapes[1].owner.interval.mapping++;
    assert(rc_registry_native_image_possible(r, 100, shapes, 2) == RC_REGISTRY_STALE);
    assert(!r->foreign_span_count);
    const RcRegistryWrite claim = declare_image(r, first.interval, at(3));
    OK(rc_registry_declare_through(r, at(8)));
    publish(r, 100, first, &written, 1, at(3));
    record(r, claim, 100, first, at(3));
    OK(rc_registry_handoff_through(r, at(3)));
    rc_registry_image_producer_native_completed(r, claim, at(3), (RcRegistryImageBinding){100, first.hold});
    OK(rc_registry_write_cancel(r, claim));
    OK(rc_registry_image_hold_release_extents(r, &first.hold, 1, 0));
    RcInterval padding = interval(9, 16, 8, 0x3010, 74);
    RcRegistryBufferSpan baseline = {padding, {7, 0, 16}};
    RcRegistryNativeImageSnapshotFragment fragment;
    uint32_t count;
    assert(rc_registry_native_image_snapshot_mixed(r, &padding, 1, &baseline, 1, at(6),
        &fragment, 1, &count, NULL) == RC_REGISTRY_BLOCKED && !count);
    rc_registry_destroy(r);
}

static void retired_independent_image_preserves_exact_padding(void) {
    for (unsigned disposition = 0; disposition < 4; ++disposition) {
        RcRegistry *r = rc_registry_create((RcRegistryConfig){32, 16, 4});
        assert(r);
        const RcInterval placement = interval(9, 0, 64, 0x1000, 17);
        const RcInterval padding = interval(9, 16, 8, 0x3010, 74);
        const RcInterval uncertain = interval(9, 28, 8, 0x301c, 74);
        const RcRegistryBufferSpan baseline = {interval(9, 0, 64, 0x3000, 74), {100, 0, 512}};
        const RcSourceRange possible[] = {{9, 0, 16}, {9, 24, 16}};
        const RcRegistryImageWriteExtent image = hold(r, 100, placement);
        const RcRegistryNativeImageWrite shape = {image, possible, 2};
        const RcRegistryWrite claim = declare_image(r, placement, at(3));
        OK(rc_registry_declare_through(r, at(12)));
        if (disposition != 2) {
            OK(rc_registry_native_image_possible(r, 100, &shape, 1));
            const unsigned spans = r->foreign_span_count;
            OK(rc_registry_native_image_possible(r, 100, &shape, 1));
            assert(r->foreign_span_count == spans);
        }
        const RcRegistryImageBinding binding = {100, image.hold};
        if (disposition == 1 || disposition == 3)
            assert(rc_registry_image_hold_recorded(r, claim, binding, at(3), 1));
        if (disposition != 1)
            publish(r, 100, image, possible, 1, at(3));
        record(r, claim, 100, image, at(3));
        OK(rc_registry_handoff_through(r, at(3)));
        rc_registry_image_producer_native_completed(r, claim, at(3), binding);
        OK(rc_registry_write_cancel(r, claim));
        if (disposition == 3) {
            RcSourceRange visible = {RC_GUEST_COMPATIBILITY_BACKING, placement.address, 16};
            OK(rc_registry_image_hold_readback(r, 100, &image, 1, &visible, 1));
        } else OK(rc_registry_image_hold_release_extents(r, &image.hold, 1, 0));
        RcRegistryNativeImageSnapshotFragment fragment;
        RcRegistryNativeImageFailure failure;
        uint32_t count = 0;
        RcRegistryResult result = rc_registry_native_image_snapshot_mixed(r, &padding, 1, &baseline, 1, at(8),
            &fragment, 1, &count, &failure);
        if (disposition == 2) {
            assert(result == RC_REGISTRY_BLOCKED && !count && failure.cause == RC_NATIVE_IMAGE_BLOCK_FOREIGN);
        } else {
            assert(result == RC_REGISTRY_OK && count == 1 && fragment.baseline == 0 && !fragment.fragment.binding.image);
            assert(fragment.native_buffer.allocation == 100 && fragment.native_buffer.offset == 528);
        }
        assert(rc_registry_native_image_snapshot_mixed(r, &uncertain, 1, &baseline, 1, at(8), &fragment, 1,
            &count, &failure) == RC_REGISTRY_BLOCKED && !count && failure.cause == RC_NATIVE_IMAGE_BLOCK_FOREIGN);
        rc_registry_destroy(r);
    }
}

'''+s[at:]
    return replace(s,'int main(void) {','int main(void) {\n    retired_independent_image_preserves_exact_padding();\n    retired_image_stays_a_provider_until_completed_supersession();\n    independent_footprint_admission_is_atomic();')
stage('tests/resource_core_native_image_check.c',fixture)
stage('runtime/resource_core_registry.h',header)
stage('runtime/resource_core_registry.c',source)
(root/'native-image-retirement.patch').write_text(patch,encoding='utf-8',newline='\n')
