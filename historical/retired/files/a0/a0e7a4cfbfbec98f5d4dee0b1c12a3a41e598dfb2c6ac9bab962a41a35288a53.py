from difflib import unified_diff
from pathlib import Path
stage=Path('build/private-mixed-image-registry')
diff=[]
def edit(name,pairs):
    p=Path(name); old=p.read_bytes().decode()
    raw=old.replace('\r\n','\n'); source=raw
    for a,b in pairs:
        assert raw.count(a)==1,(name,a[:120],raw.count(a))
        raw=raw.replace(a,b,1)
    assert raw!=source
    final=raw.replace('\n','\r\n') if '\r\n' in old else raw
    (stage/'edit'/p).write_bytes(final.encode())
    diff.extend(unified_diff(old.splitlines(True),final.splitlines(True),f'a/{name}',f'b/{name}'))

edit('runtime/resource_core_registry.h',[
('''// True only if every demand has the same validated native winner.''','''typedef struct {
    RcRegistryNativeImageFragment fragment;
    RcRegistryBufferLocation native_buffer;
    uint32_t baseline;
} RcRegistryNativeImageSnapshotFragment;
// Each baseline is a retained, positively initialized device-only physical buffer in the actual current mapping.
// Its caller proves backing lifetime and that writes in this domain preserve ordered registry authority. A virtual
// mapping alone supplies no origin. The snapshot partitions each demand into exact image or buffer providers.
// Image fragments have baseline UINT32_MAX and no buffer. Buffer fragments name the exact baseline and affine
// native offset, with a zero output only for its initialized origin. No fragment is returned on failure.
RcRegistryResult rc_registry_native_image_snapshot_mixed(RcRegistry *, const RcInterval *, uint32_t count,
    const RcRegistryBufferSpan *baselines, uint32_t baseline_count, RcRegistryPosition read,
    RcRegistryNativeImageSnapshotFragment *, uint32_t capacity, uint32_t *fragment_count,
    RcRegistryNativeImageFailure *);
// True only if every demand has the same validated native winner.'''),
])

edit('runtime/resource_core_registry.c',[
('''    RcRegistryNativeImageFailure *failure;
    int ambiguous, bound_snapshot;
} NativeImageSlice;

static int native_projection_select''','''    RcRegistryNativeImageFailure *failure;
    const RcRegistryBufferSpan *baseline;
    RcRegistryBufferLocation buffer;
    RcRegistryPosition buffer_output;
    int ambiguous, bound_snapshot, buffer_conflict, use_buffer;
} NativeImageSlice;

static RcRegistryPosition native_snapshot_buffer_output(const RcRegistry *r, const Writer *w, RcRegistryPosition read) {
    if (w->kind != RC_REGISTRY_BUFFER || w->kinds != (1u << RC_REGISTRY_BUFFER) || w->guard || w->unordered ||
        w->state == WRITE_HOLD || w->foreign_coverage || w->native_buffer_conflict || !w->native_buffer.allocation ||
        (w->diagnostic_flags & RC_REGISTRY_DIAG_ABANDONED)) return (RcRegistryPosition){0};
    RcRegistryPosition output = w->state == WRITE_FOREIGN ? w->visibility_latest : w->position;
    if (!rc_registry_position_valid(output) || rc_registry_position_compare(output, read) >= 0 ||
        (w->state == WRITE_FOREIGN && rc_registry_position_compare(w->visibility_position, output)) ||
        (output.scene != read.scene && rc_registry_position_compare(output, r->handed) > 0))
        return (RcRegistryPosition){0};
    return output;
}

static void native_snapshot_select_buffer(RcRegistry *r, const Writer *w, NativeImageSlice *slice) {
    if (!slice->baseline) return;
    RcRegistryPosition output = native_snapshot_buffer_output(r, w, slice->read);
    if (!rc_registry_position_valid(output)) return;
    const RcSourceRange range = w->interval.range;
    if (range.offset >= slice->end) return;
    if (range.offset > slice->range.offset) {
        slice->end = range.offset;
        return;
    }
    const uint64_t end = range.offset + range.size;
    if (end < slice->end) slice->end = end;
    RcRegistryBufferLocation actual = w->native_buffer;
    actual.offset += slice->range.offset - range.offset;
    const int mismatch = !buffer_native_equal(slice->buffer, actual);
    int newer = rc_registry_position_compare(output, slice->buffer_output);
    if (newer > 0) {
        slice->buffer_output = output;
        slice->buffer_conflict = mismatch;
    } else if (!newer && mismatch) slice->buffer_conflict = 1;
}

static int native_projection_select'''),
('''    if (w->state != WRITE_HOLD) return 0;
    for (const NativeImageProjection *p = w->native_projection; p; p = p->next) {
        if (rc_registry_position_compare(p->output, slice->read) >= 0) continue;''','''    if (w->state != WRITE_HOLD) {
        native_snapshot_select_buffer(r, w, slice);
        return 0;
    }
    for (const NativeImageProjection *p = w->native_projection; p; p = p->next) {
        if (rc_registry_position_compare(p->output, slice->read) >= 0) continue;'''),
('''    RcRegistryPosition winner = slice->winner ? slice->winner->output : (RcRegistryPosition){0};
    if (w->state == WRITE_HOLD) {''','''    RcRegistryPosition winner = slice->use_buffer ? slice->buffer_output :
        slice->winner ? slice->winner->output : (RcRegistryPosition){0};
    if (w->state == WRITE_HOLD) {'''),
('''        if (rc_registry_position_valid(w->native_output)) {
            if (slice->bound_snapshot && w->native_bound_whole && !w->native_conflict) {''','''        if (rc_registry_position_valid(w->native_output)) {
            // A physically bound optimal image can clobber the raw buffer, including its padding.
            // Ignore that placement only under a later exact overwrite to the selected native buffer.
            if (slice->use_buffer)
                return rc_registry_position_compare(w->native_output, winner) >= 0 &&
                    native_projection_blocked(slice, w, i, RC_NATIVE_IMAGE_BLOCK_UNPROJECTED, w->native_output);
            if (slice->bound_snapshot && w->native_bound_whole && !w->native_conflict) {'''),
('''    if (w->guard) return native_projection_blocked(slice, w, i, RC_NATIVE_IMAGE_BLOCK_GUARD, w->position);
    if (w->state == WRITE_FOREIGN)''','''    if (w->guard) return native_projection_blocked(slice, w, i, RC_NATIVE_IMAGE_BLOCK_GUARD, w->position);
    if (slice->use_buffer && w->kind == RC_REGISTRY_BUFFER) {
        RcRegistryPosition output = native_snapshot_buffer_output(r, w, slice->read);
        if (rc_registry_position_valid(output) && !rc_registry_position_compare(output, winner)) {
            RcRegistryBufferLocation actual = w->native_buffer;
            actual.offset += slice->range.offset - w->interval.range.offset;
            if (buffer_native_equal(actual, slice->buffer)) return 0;
        }
    }
    if (w->state == WRITE_FOREIGN)'''),
('''    if (!slice->winner) {
        if (slice->failure) authority_overlaps(r, slice->range, native_projection_blocker, slice);''','''    if (slice->baseline) {
        RcRegistryPosition image_output = slice->winner ? slice->winner->output : (RcRegistryPosition){0};
        int newer = rc_registry_position_compare(slice->buffer_output, image_output);
        if (slice->winner && !newer) return RC_NATIVE_IMAGE_READ_AMBIGUOUS;
        slice->use_buffer = !slice->winner || newer > 0;
        if (slice->use_buffer) {
            int blocked = authority_overlaps(r, slice->range, native_projection_blocker, slice);
            return blocked || slice->buffer_conflict ? RC_NATIVE_IMAGE_READ_BLOCKED : RC_NATIVE_IMAGE_READ_OK;
        }
    }
    if (!slice->winner) {
        if (slice->failure) authority_overlaps(r, slice->range, native_projection_blocker, slice);'''),
('''static RcRegistryResult native_image_fragments(RcRegistry *r, const RcInterval *demands, uint32_t count,''','''typedef struct {
    const RcRegistryBufferSpan *baselines;
    RcRegistryNativeImageSnapshotFragment *out;
    uint32_t count;
} NativeImageMixed;

static const RcRegistryBufferSpan *native_snapshot_baseline(const NativeImageMixed *mixed, RcInterval demand,
    uint32_t *index) {
    if (!mixed) return NULL;
    const RcRegistryBufferSpan *found = NULL;
    for (uint32_t i = 0; i < mixed->count; ++i) {
        const RcRegistryBufferSpan *base = &mixed->baselines[i];
        const RcInterval span = base->interval;
        if (span.mapping != demand.mapping || span.range.backing != demand.range.backing ||
            span.range.offset > demand.range.offset || demand.range.size > span.range.size) continue;
        const uint64_t delta = demand.range.offset - span.range.offset;
        if (delta > span.range.size - demand.range.size || demand.address != span.address + delta) continue;
        if (found) return NULL; // An overlapping baseline vector supplies no unambiguous raw receipt.
        found = base;
        *index = i;
    }
    return found;
}

static RcRegistryResult native_image_fragments(RcRegistry *r, const RcInterval *demands, uint32_t count,'''),
('''    uint32_t *fragment_count, RcRegistryNativeImageFailure *failure, int bound_snapshot) {
    if (failure) *failure = (RcRegistryNativeImageFailure){0};
    if (fragment_count) *fragment_count = 0;
    if (!r || !demands || !count || (capacity && !out) || !fragment_count || !rc_registry_position_valid(read)) {''','''    uint32_t *fragment_count, RcRegistryNativeImageFailure *failure, int bound_snapshot, const NativeImageMixed *mixed) {
    if (failure) *failure = (RcRegistryNativeImageFailure){0};
    if (fragment_count) *fragment_count = 0;
    if (!r || !demands || !count || !fragment_count || !rc_registry_position_valid(read) ||
        (capacity && !(mixed ? mixed->out != NULL : out != NULL)) || (mixed && mixed->count && !mixed->baselines)) {'''),
('''    lock_registry(r);
    RcRegistryResult result = RC_REGISTRY_OK;
    uint32_t used = 0;
    if (r->stats.fail_closed || !read_position_open(r, read)) {''','''    if (mixed) for (uint32_t j = 0; j < mixed->count; ++j) {
        if (!buffer_native_span_valid(mixed->baselines[j]) || !mixed->baselines[j].native.incarnation) {
            if (failure) failure->gate = RC_NATIVE_IMAGE_READ_INVALID_DEMAND;
            return RC_REGISTRY_INVALID;
        }
    }
    lock_registry(r);
    RcRegistryResult result = RC_REGISTRY_OK;
    uint32_t used = 0;
    if (r->stats.fail_closed || !read_position_open(r, read)) {'''),
('''        RcSourceRange remaining = demands[i].range;
        while (remaining.size) {
            NativeImageSlice slice = {.range = remaining, .read = read, .end = remaining.offset + remaining.size,
                                      .failure = failure, .bound_snapshot = bound_snapshot};''','''        RcSourceRange remaining = demands[i].range;
        uint32_t baseline_index = UINT32_MAX;
        const RcRegistryBufferSpan *baseline = native_snapshot_baseline(mixed, demands[i], &baseline_index);
        while (remaining.size) {
            NativeImageSlice slice = {.range = remaining, .read = read, .end = remaining.offset + remaining.size,
                .failure = failure, .bound_snapshot = bound_snapshot, .baseline = baseline};
            if (baseline) {
                slice.buffer = baseline->native;
                slice.buffer.offset += remaining.offset - baseline->interval.range.offset;
            }'''),
('''                RcRegistryNativeImageFragment fragment = {.interval = {
                    .address = held->image_address + (slice.range.offset - held->interval.range.offset),
                    .mapping = held->image_mapping, .range = slice.range},
                    .binding = slice.binding, .output = slice.winner->output, .demand = i};
                if (used && native_fragment_adjacent(&out[used - 1], &fragment))
                    out[used - 1].interval.range.size += slice.range.size;
                else if (used == capacity) {
                    native_fragment_failure(failure, RC_NATIVE_IMAGE_READ_CAPACITY, demands[i], i, &slice);
                    result = RC_REGISTRY_CAPACITY;
                    break;
                }
                else out[used++] = fragment;''','''                RcRegistryNativeImageSnapshotFragment result_fragment = {.baseline = UINT32_MAX};
                RcRegistryNativeImageFragment *fragment = &result_fragment.fragment;
                fragment->demand = i;
                fragment->interval.range = slice.range;
                if (slice.use_buffer) {
                    fragment->interval.address =
                        baseline->interval.address + (slice.range.offset - baseline->interval.range.offset);
                    fragment->interval.mapping = baseline->interval.mapping;
                    fragment->output = slice.buffer_output;
                    result_fragment.baseline = baseline_index;
                    result_fragment.native_buffer = slice.buffer;
                } else {
                    fragment->interval.address = held->image_address + (slice.range.offset - held->interval.range.offset);
                    fragment->interval.mapping = held->image_mapping;
                    fragment->binding = slice.binding;
                    fragment->output = slice.winner->output;
                }
                RcRegistryNativeImageSnapshotFragment *prior_mixed = mixed && used ? &mixed->out[used - 1] : NULL;
                RcRegistryNativeImageFragment *prior = !used ? NULL : mixed ? &prior_mixed->fragment : &out[used - 1];
                if (prior && (!mixed || prior_mixed->baseline == result_fragment.baseline) &&
                    native_fragment_adjacent(prior, fragment))
                    prior->interval.range.size += slice.range.size;
                else if (used == capacity) {
                    native_fragment_failure(failure, RC_NATIVE_IMAGE_READ_CAPACITY, demands[i], i, &slice);
                    result = RC_REGISTRY_CAPACITY;
                    break;
                } else {
                    if (mixed) mixed->out[used] = result_fragment;
                    else out[used] = *fragment;
                    used++;
                }'''),
('''    return native_image_fragments(r, demands, count, read, 0, out, capacity, fragment_count, NULL, 0);''','''    return native_image_fragments(r, demands, count, read, 0, out, capacity, fragment_count, NULL, 0, NULL);'''),
('''    return native_image_fragments(r, demands, count, read, 0, out, capacity, fragment_count, failure, 0);''','''    return native_image_fragments(r, demands, count, read, 0, out, capacity, fragment_count, failure, 0, NULL);'''),
('''    return native_image_fragments(r, demands, count, read, 0, out, capacity, fragment_count, failure, 1);
}''','''    return native_image_fragments(r, demands, count, read, 0, out, capacity, fragment_count, failure, 1, NULL);
}

RcRegistryResult rc_registry_native_image_snapshot_mixed(RcRegistry *r, const RcInterval *demands, uint32_t count,
    const RcRegistryBufferSpan *baselines, uint32_t baseline_count, RcRegistryPosition read,
    RcRegistryNativeImageSnapshotFragment *out, uint32_t capacity, uint32_t *fragment_count,
    RcRegistryNativeImageFailure *failure) {
    const NativeImageMixed mixed = {.baselines = baselines, .out = out, .count = baseline_count};
    return native_image_fragments(r, demands, count, read, 0, NULL, capacity, fragment_count, failure, 1, &mixed);
}'''),
('''native_image_fragments(r, demands, count, read, image, NULL, 0, &fragments, NULL, 0)''','''native_image_fragments(r, demands, count, read, image, NULL, 0, &fragments, NULL, 0, NULL)'''),
])

edit('tests/resource_core_native_image_check.c',[
('''int main(void) {
    clear_and_copy_keep_their_exact_same_image_planes();''','''static void mixed_snapshot_uses_only_exact_current_providers(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 24, 4});
    assert(r);
    const RcInterval place = interval(9, 0, 64, 0x1000, 17);
    const RcInterval demand = interval(9, 0, 64, 0x5000, 18);
    const RcRegistryBufferSpan baseline = {demand, {20, 2, 512}};
    const RcSourceRange drawn = {9, 16, 16};
    const RcRegistryImageWriteExtent image = hold(r, 100, place);
    RcRegistryWrite draw = declare_image(r, place, at(3));
    RcRegistryBufferSpan buffer = {interval(9, 24, 24, 0x5018, 18), {20, 2, 536}};
    RcRegistryWrite typed, opaque;
    OK(rc_registry_write_begin_at(r, buffer.interval.range, RC_REGISTRY_BUFFER, at(5), &typed));
    OK(rc_registry_write_begin_at(r, buffer.interval.range, RC_REGISTRY_BUFFER, at(7), &opaque));
    OK(rc_registry_declare_through(r, at(18)));
    publish(r, 100, image, &drawn, 1, at(3));
    record(r, draw, 100, image, at(3));
    OK(rc_registry_buffer_write_record(r, typed, buffer, at(5)));
    // This read-modify-write receipt may touch bytes, but cannot substitute an exact written plane.
    OK(rc_registry_buffer_access_record(r, opaque, buffer, at(7)));
    RcRegistryNativeImageFailure failure;
    RcRegistryNativeImageSnapshotFragment fragments[5];
    uint32_t count = 0;
    assert(rc_registry_native_image_snapshot_mixed(r, &demand, 1, NULL, 0, at(4), fragments, 5, &count, &failure) ==
           RC_REGISTRY_BLOCKED && !count && failure.gate == RC_NATIVE_IMAGE_READ_NO_PRODUCER);
    OK(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &baseline, 1, at(4), fragments, 5, &count, &failure));
    assert(count == 3 && !failure.gate);
    assert(fragments[0].baseline == 0 && !fragments[0].fragment.binding.image &&
           fragments[0].native_buffer.allocation == 20 && fragments[0].native_buffer.offset == 512 &&
           fragments[0].fragment.interval.mapping == 18 && fragments[0].fragment.interval.range.size == 16 &&
           !rc_registry_position_valid(fragments[0].fragment.output));
    assert(fragments[1].baseline == UINT32_MAX && !fragments[1].native_buffer.allocation);
    expect_fragment(fragments[1].fragment, 0, 100, image.hold, interval(9,16,16,0x1010,17), at(3));
    assert(fragments[2].fragment.interval.address == 0x5020 && fragments[2].native_buffer.offset == 544);

    OK(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &baseline, 1, at(6), fragments, 5, &count, &failure));
    assert(count == 4 && fragments[1].fragment.interval.range.size == 8);
    assert(fragments[2].baseline == 0 && fragments[2].native_buffer.offset == 536 &&
           fragments[2].fragment.output.ordinal == 5 && fragments[2].fragment.interval.range.size == 24);
    assert(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &baseline, 1, at(6), fragments, 3, &count, &failure) ==
           RC_REGISTRY_CAPACITY && !count);
    assert(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &baseline, 1, at(8), fragments, 5, &count, &failure) ==
           RC_REGISTRY_BLOCKED && !count && failure.blocker.id == opaque.id);

    RcRegistryBufferSpan replaced = baseline;
    replaced.interval.mapping++;
    assert(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &replaced, 1, at(6), fragments, 5, &count, &failure) ==
           RC_REGISTRY_BLOCKED && !count);
    replaced = baseline;
    replaced.native.incarnation++;
    assert(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &replaced, 1, at(6), fragments, 5, &count, &failure) ==
           RC_REGISTRY_BLOCKED && !count && failure.blocker.id == typed.id);

    OK(rc_registry_write_cancel(r, opaque));
    OK(rc_registry_write_cancel(r, typed));
    OK(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &baseline, 1, at(8), fragments, 5, &count, &failure));
    assert(count == 3);
    OK(rc_registry_handoff_through(r, at(8)));
    OK(rc_registry_write_cancel(r, draw));
    OK(rc_registry_image_hold_release_extents(r, &image.hold, 1, 0));
    assert(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &baseline, 1, at(10), fragments, 5, &count, &failure) ==
           RC_REGISTRY_BLOCKED && !count && failure.cause == RC_NATIVE_IMAGE_BLOCK_FOREIGN);
    rc_registry_destroy(r);
}

static void mixed_snapshot_does_not_use_raw_padding_under_bound_image(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
    assert(r);
    const RcInterval place = interval(9, 0, 64, 0x1000, 17);
    const RcInterval demand = interval(9, 32, 16, 0x2040, 18);
    const RcSourceRange meaningful = {9, 0, 32};
    const RcRegistryBufferSpan baseline = {demand, {20, 2, 512}};
    const RcRegistryImageWriteExtent image = hold(r, 100, place);
    RcRegistryWrite clear = declare_image(r, place, at(3)), typed;
    OK(rc_registry_write_begin_at(r, demand.range, RC_REGISTRY_BUFFER, at(5), &typed));
    OK(rc_registry_declare_through(r, at(12)));
    const RcRegistryNativeImageWrite write = {image, &meaningful, 1};
    assert(rc_registry_native_image_written(r, 100, &place, &image.hold, 1, at(3)));
    OK(rc_registry_native_image_bound_written(r, 100, &write, 1, at(3)));
    record(r, clear, 100, image, at(3));
    OK(rc_registry_buffer_write_record(r, typed, baseline, at(5)));
    RcRegistryNativeImageFailure failure;
    RcRegistryNativeImageSnapshotFragment fragment;
    uint32_t count = 0;
    assert(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &baseline, 1, at(4), &fragment, 1, &count, &failure) ==
        RC_REGISTRY_BLOCKED && !count && failure.blocker.id == image.hold.id);
    OK(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &baseline, 1, at(6), &fragment, 1, &count, &failure));
    assert(count == 1 && !fragment.fragment.binding.image && fragment.baseline == 0 &&
           fragment.fragment.output.ordinal == 5 && fragment.native_buffer.offset == 512);
    OK(rc_registry_handoff_through(r, at(7)));
    OK(rc_registry_write_submit(r, typed, 1));
    OK(rc_registry_write_complete(r, typed, 0));
    OK(rc_registry_write_cancel(r, clear));
    OK(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &baseline, 1, at(8), &fragment, 1, &count, &failure));
    assert(count == 1 && fragment.fragment.output.ordinal == 5 && fragment.native_buffer.offset == 512);
    rc_registry_destroy(r);
}

int main(void) {
    mixed_snapshot_uses_only_exact_current_providers();
    mixed_snapshot_does_not_use_raw_padding_under_bound_image();
    clear_and_copy_keep_their_exact_same_image_planes();'''),
])
(stage/'mixed-image-registry.patch').write_bytes(''.join(diff).encode())