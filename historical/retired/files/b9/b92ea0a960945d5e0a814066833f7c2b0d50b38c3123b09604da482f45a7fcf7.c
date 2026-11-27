#include <assert.h>
#include <stdio.h>

#define RC_REGISTRY_SINGLE_THREADED 1
#include "../runtime/resource_core_registry.c"

#define OK(call) assert((call) == RC_REGISTRY_OK)

static RcRegistryPosition at(uint64_t ordinal) { return (RcRegistryPosition){1, ordinal}; }

static RcInterval interval(uint64_t backing, uint64_t offset, uint64_t size, uint64_t address, uint64_t mapping) {
    return (RcInterval){.address = address, .mapping = mapping, .range = {backing, offset, size}};
}

static RcRegistryImageWriteExtent hold(RcRegistry *r, uint64_t image, RcInterval captured) {
    RcRegistryImageWriteExtent owner = {.interval = captured};
    OK(rc_registry_image_hold_begin_extents(r, image, &captured, 1, &owner.hold));
    return owner;
}

static RcRegistryWrite declare_image(RcRegistry *r, RcInterval captured, RcRegistryPosition output) {
    RcRegistryWrite writer;
    OK(rc_registry_write_begin_at(r, captured.range, RC_REGISTRY_IMAGE, output, &writer));
    OK(rc_registry_image_producer_add(r, writer, output));
    return writer;
}

static void publish(RcRegistry *r, uint64_t image, RcRegistryImageWriteExtent owner,
                    const RcSourceRange *written, uint32_t count, RcRegistryPosition output) {
    const RcRegistryNativeImageWrite write = {owner, written, count};
    OK(rc_registry_native_image_write_fragments(r, image, &write, 1, output));
}

static void record(RcRegistry *r, RcRegistryWrite writer, uint64_t image, RcRegistryImageWriteExtent owner,
                   RcRegistryPosition output) {
    const RcRegistryImageBinding binding = {image, owner.hold};
    OK(rc_registry_image_producer_resolve(r, writer, output, &binding, 0));
}

static void expect_fragment(RcRegistryNativeImageFragment f, uint32_t demand, uint64_t image,
                            RcRegistryWrite owner, RcInterval source, RcRegistryPosition output) {
    assert(f.demand == demand && f.binding.image == image);
    assert(f.binding.hold.id == owner.id && f.binding.hold.index == owner.index);
    assert(f.interval.address == source.address && f.interval.mapping == source.mapping);
    assert(rc_range_equal(f.interval.range, source.range) && !rc_registry_position_compare(f.output, output));
}

static void latest_exact_sparse_alias(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
    assert(r);
    RcInterval a = interval(2, 100, 60, 0x1000, 10), b = interval(2, 100, 60, 0x2000, 20);
    RcInterval demands[] = {interval(2, 100, 60, 0x3000, 30), interval(2, 125, 5, 0x9000, 40)};
    RcRegistryImageWriteExtent old = hold(r, 100, a), newer = hold(r, 200, b);
    RcRegistryWrite first = declare_image(r, a, at(3)), second = declare_image(r, b, at(9));
    const RcSourceRange center = {2, 120, 20};
    OK(rc_registry_declare_through(r, at(12)));
    publish(r, 100, old, &a.range, 1, at(3));
    assert(!rc_registry_native_image_has_prior_projection(r, demands, 2, at(2)));
    assert(rc_registry_native_image_has_prior_projection(r, demands, 2, at(4)));
    assert(!rc_registry_native_image_covers(r, 100, demands, 1, at(4)));
    record(r, first, 100, old, at(3));
    publish(r, 200, newer, &center, 1, at(9));
    RcRegistryNativeImageFragment output[4];
    uint32_t count;
    assert(rc_registry_native_image_fragments(r, demands, 1, at(10), output, 4, &count) == RC_REGISTRY_BLOCKED && !count);
    record(r, second, 200, newer, at(9));
    OK(rc_registry_native_image_fragments(r, demands, 1, at(8), output, 4, &count));
    assert(count == 1);
    assert(rc_registry_native_image_covers(r, 100, demands, 1, at(8)));
    assert(!rc_registry_native_image_covers(r, 200, demands, 1, at(8)));
    expect_fragment(output[0], 0, 100, old.hold, a, at(3));
    assert(rc_registry_native_image_fragments(r, demands, 2, at(10), output, 3, &count) == RC_REGISTRY_CAPACITY && !count);
    OK(rc_registry_native_image_fragments(r, demands, 2, at(10), output, 4, &count));
    assert(count == 4);
    assert(!rc_registry_native_image_covers(r, 100, demands, 2, at(10)));
    assert(!rc_registry_native_image_covers(r, 200, demands, 2, at(10)));
    assert(rc_registry_native_image_covers(r, 200, demands + 1, 1, at(10)));
    expect_fragment(output[0], 0, 100, old.hold, interval(2, 100, 20, 0x1000, 10), at(3));
    expect_fragment(output[1], 0, 200, newer.hold, interval(2, 120, 20, 0x2014, 20), at(9));
    expect_fragment(output[2], 0, 100, old.hold, interval(2, 140, 20, 0x1028, 10), at(3));
    expect_fragment(output[3], 1, 200, newer.hold, interval(2, 125, 5, 0x2019, 20), at(9));

    OK(rc_registry_handoff_through(r, at(9)));
    // The command claim is consumed by its confirmed persistent image hold after native handoff.
    OK(rc_registry_write_cancel(r, first));
    OK(rc_registry_write_cancel(r, second));
    rc_registry_image_hold_forget(r, newer.hold);
    assert(!rc_registry_native_image_covers(r, 200, demands + 1, 1, at(10)));
    assert(rc_registry_native_image_fragments(r, demands, 1, at(10), output, 4, &count) == RC_REGISTRY_BLOCKED);
    RcInterval untouched = interval(2, 100, 20, 0x9000, 44);
    OK(rc_registry_native_image_fragments(r, &untouched, 1, at(10), output, 4, &count));
    // A replacement mapping with the same guest address cannot consume the old backing's provider.
    RcInterval replacement = interval(22, 100, 20, untouched.address, 45);
    OK(rc_registry_range_gone(r, untouched.range));
    assert(rc_registry_native_image_fragments(r, &replacement, 1, at(10), output, 4, &count) == RC_REGISTRY_BLOCKED);
    assert(!rc_registry_native_image_covers(r, 100, &replacement, 1, at(10)));
    assert(!rc_registry_native_image_has_prior_projection(r, &replacement, 1, at(10)));
    OK(rc_registry_native_image_fragments(r, &untouched, 1, at(10), output, 4, &count));
    OK(rc_registry_image_hold_release_extents(r, &newer.hold, 1, 0));
    assert(rc_registry_native_image_fragments(r, demands, 1, at(10), output, 4, &count) == RC_REGISTRY_BLOCKED);
    assert(!rc_registry_native_image_covers(r, 100, demands, 1, at(10)));
    rc_registry_destroy(r);
}

static void canceled_and_settled_writes(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
    assert(r);
    RcInterval a = interval(2, 100, 60, 0x1000, 10);
    RcRegistryImageWriteExtent owner = hold(r, 100, a);
    RcRegistryWrite first = declare_image(r, a, at(3)), discarded = declare_image(r, a, at(7));
    RcRegistryWrite cpu_visible, later_guard;
    const RcSourceRange middle = {2, 115, 4};
    OK(rc_registry_write_begin_at(r, middle, RC_REGISTRY_BUFFER, at(11), &cpu_visible));
    OK(rc_registry_write_guard_begin_at(r, RC_REGISTRY_UNKNOWN, at(15), &later_guard));
    OK(rc_registry_declare_through(r, at(18)));
    publish(r, 100, owner, &a.range, 1, at(3));
    record(r, first, 100, owner, at(3));
    publish(r, 100, owner, &middle, 1, at(7));
    record(r, discarded, 100, owner, at(7));
    RcRegistryNativeImageFragment output[3];
    uint32_t count;
    OK(rc_registry_native_image_fragments(r, &a, 1, at(8), output, 3, &count));
    assert(count == 3 && output[1].output.ordinal == 7);
    OK(rc_registry_handoff_through(r, at(3)));
    OK(rc_registry_write_cancel(r, first));
    OK(rc_registry_write_abandon(r, discarded, 0));
    OK(rc_registry_handoff_through(r, at(9)));
    OK(rc_registry_native_image_fragments(r, &a, 1, at(10), output, 3, &count));
    assert(count == 1 && output[0].output.ordinal == 3);
    assert(rc_registry_native_image_covers(r, 100, &a, 1, at(10)));
    assert(rc_registry_native_image_fragments(r, &a, 1, at(12), output, 3, &count) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_handoff_through(r, at(11)));
    OK(rc_registry_write_submit(r, cpu_visible, 1));
    OK(rc_registry_write_complete(r, cpu_visible, 1));
    RcInterval left = interval(2, 100, 15, 0x4000, 40), right = interval(2, 119, 41, 0x4040, 40);
    OK(rc_registry_native_image_fragments(r, &left, 1, at(14), output, 3, &count));
    OK(rc_registry_native_image_fragments(r, &right, 1, at(14), output, 3, &count));
    assert(rc_registry_native_image_fragments(r, &a, 1, at(14), output, 3, &count) == RC_REGISTRY_BLOCKED);
    assert(rc_registry_native_image_fragments(r, &right, 1, at(16), output, 3, &count) == RC_REGISTRY_BLOCKED);
    assert(!rc_registry_native_image_covers(r, 100, &right, 1, at(16)));
    OK(rc_registry_write_cancel(r, later_guard));
    OK(rc_registry_native_image_fragments(r, &right, 1, at(16), output, 3, &count));
    OK(rc_registry_cpu_changed(r, (RcSourceRange){2, 121, 4}));
    assert(rc_registry_native_image_fragments(r, &right, 1, at(16), output, 3, &count) == RC_REGISTRY_BLOCKED);
    right.range.offset = 125;
    right.range.size = 35;
    OK(rc_registry_native_image_fragments(r, &right, 1, at(16), output, 3, &count));
    rc_registry_destroy(r);
}

static void contradictory_output_cannot_be_proved_after_handoff(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 12, 4});
    assert(r);
    RcInterval a = interval(2, 100, 60, 0x1000, 10), b = interval(2, 120, 20, 0x2000, 20);
    RcRegistryImageWriteExtent owner = hold(r, 100, a), other = hold(r, 200, b);
    RcRegistryWrite first = declare_image(r, a, at(3)), overlap = declare_image(r, b, at(3));
    OK(rc_registry_declare_through(r, at(8)));
    publish(r, 100, owner, &a.range, 1, at(3));
    publish(r, 200, other, &b.range, 1, at(3));
    record(r, first, 100, owner, at(3));
    record(r, overlap, 200, other, at(3));
    RcRegistryNativeImageFragment output[3];
    uint32_t count;
    assert(rc_registry_native_image_fragments(r, &a, 1, at(4), output, 3, &count) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_cancel(r, overlap));
    OK(rc_registry_native_image_fragments(r, &a, 1, at(4), output, 3, &count));
    rc_registry_image_producer_invalidate(r, first);
    OK(rc_registry_handoff_through(r, at(3)));
    OK(rc_registry_write_cancel(r, first));
    assert(rc_registry_native_image_fragments(r, &a, 1, at(4), output, 3, &count) == RC_REGISTRY_BLOCKED && !count);
    rc_registry_destroy(r);
}

static void unprojected_actual_output_survives_claim_retirement(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 12, 4});
    assert(r);
    RcInterval a = interval(2, 100, 60, 0x1000, 10);
    RcInterval partial = interval(2, 120, 20, 0x1014, 10), left = interval(2, 100, 20, 0x1000, 10);
    RcRegistryImageWriteExtent owner = hold(r, 100, a);
    RcRegistryWrite first = declare_image(r, a, at(3));
    RcRegistryWrite canceled = declare_image(r, partial, at(7));
    RcRegistryWrite actual = declare_image(r, partial, at(11));
    RcRegistryWrite unknown = declare_image(r, partial, at(15));
    OK(rc_registry_declare_through(r, at(16)));
    publish(r, 100, owner, &a.range, 1, at(3));
    record(r, first, 100, owner, at(3));
    record(r, canceled, 100, owner, at(7));
    RcRegistryNativeImageFragment output[3];
    uint32_t count;
    assert(rc_registry_native_image_fragments(r, &a, 1, at(8), output, 3, &count) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_abandon(r, canceled, 0));
    OK(rc_registry_native_image_fragments(r, &a, 1, at(8), output, 3, &count));
    record(r, actual, 100, owner, at(11));
    assert(rc_registry_native_image_fragments(r, &a, 1, at(12), output, 3, &count) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_handoff_through(r, at(11)));
    // A shared effect with an authoritative image owner can drop its command claim after the real handoff.
    OK(rc_registry_write_cancel(r, first));
    OK(rc_registry_write_cancel(r, actual));
    assert(rc_registry_native_image_fragments(r, &a, 1, at(12), output, 3, &count) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_native_image_fragments(r, &left, 1, at(12), output, 3, &count));
    // A tentative fragment report without positive destination binding must not survive known cancellation.
    publish(r, 100, owner, &left.range, 1, at(15));
    OK(rc_registry_image_producer_resolve(r, unknown, at(15), NULL, 0));
    assert(rc_registry_native_image_fragments(r, &left, 1, at(16), output, 3, &count) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_cancel(r, unknown));
    OK(rc_registry_native_image_fragments(r, &left, 1, at(16), output, 3, &count));
    rc_registry_destroy(r);
}

static void exact_fragment_capacity(void) {
    enum { SPANS = 4096 };
    RcRegistry *r = rc_registry_create((RcRegistryConfig){512, 8, 4});
    assert(r);
    RcInterval a = interval(2, 0, SPANS * 4, 0x10000, 10), b = interval(2, 0, SPANS * 4, 0x20000, 20);
    RcRegistryImageWriteExtent older = hold(r, 100, a), newer = hold(r, 200, b);
    RcRegistryWrite first = declare_image(r, a, at(3)), second = declare_image(r, b, at(5));
    RcSourceRange *meaningful = malloc(SPANS * sizeof *meaningful);
    RcRegistryNativeImageFragment *output = malloc(SPANS * 2 * sizeof *output);
    assert(meaningful && output);
    for (uint32_t i = 0; i < SPANS; ++i) meaningful[i] = (RcSourceRange){2, (uint64_t)i * 4, 2};
    OK(rc_registry_declare_through(r, at(6)));
    publish(r, 100, older, &a.range, 1, at(3));
    record(r, first, 100, older, at(3));
    publish(r, 200, newer, meaningful, SPANS, at(5));
    record(r, second, 200, newer, at(5));
    uint32_t count;
    assert(rc_registry_native_image_fragments(r, &a, 1, at(6), output, SPANS, &count) == RC_REGISTRY_CAPACITY && !count);
    OK(rc_registry_native_image_fragments(r, &a, 1, at(6), output, SPANS * 2, &count));
    assert(count == SPANS * 2 && rc_registry_stats(r).writers == 4);
    for (uint32_t i = 0; i < count; ++i) {
        assert(output[i].interval.range.offset == (uint64_t)i * 2 && output[i].interval.range.size == 2);
        assert(output[i].binding.image == (i & 1 ? 100 : 200));
    }
    free(output);
    rc_registry_destroy(r);

    r = rc_registry_create((RcRegistryConfig){1, 4, 4});
    assert(r);
    RcInterval other = interval(3, 0, 64, 0x30000, 30);
    older = hold(r, 100, a);
    newer = hold(r, 100, other);
    OK(rc_registry_declare_through(r, at(6)));
    const RcRegistryNativeImageWrite oversized[] = {{newer, &other.range, 1}, {older, meaningful, SPANS}};
    assert(rc_registry_native_image_write_fragments(r, 100, oversized, 2, at(5)) == RC_REGISTRY_CAPACITY);
    assert(!r->native_projection_spans && !rc_registry_stats(r).fail_closed);
    rc_registry_destroy(r);

    r = rc_registry_create((RcRegistryConfig){2, 4, 4});
    assert(r);
    older = hold(r, 100, a);
    first = declare_image(r, a, at(3));
    second = declare_image(r, a, at(5));
    OK(rc_registry_declare_through(r, at(8)));
    publish(r, 100, older, &a.range, 1, at(3));
    record(r, first, 100, older, at(3));
    const RcRegistryNativeImageWrite blocked = {older, meaningful, SPANS};
    assert(rc_registry_native_image_write_fragments(r, 100, &blocked, 1, at(5)) == RC_REGISTRY_CAPACITY);
    record(r, second, 100, older, at(5));
    RcRegistryNativeImageFragment single;
    assert(rc_registry_native_image_fragments(r, &a, 1, at(6), &single, 1, &count) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_cancel(r, second));
    OK(rc_registry_native_image_fragments(r, &a, 1, at(8), &single, 1, &count));
    assert(count == 1 && single.output.ordinal == 3);
    free(meaningful);
    rc_registry_destroy(r);
}

static void relocate_whole_bound_image(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
    assert(r);
    const RcInterval old_parts[] = {
        interval(2, 100, 40, 0x1000, 10),
        interval(3, 200, 60, 0x1028, 11),
    };
    RcRegistryWrite owners[2];
    OK(rc_registry_image_hold_begin_extents(r, 100, old_parts, 2, owners));
    const RcRegistryImageWriteExtent holds[] = {{old_parts[0], owners[0]}, {old_parts[1], owners[1]}};
    RcRegistryWrite old_writes[] = {declare_image(r, old_parts[0], at(3)), declare_image(r, old_parts[1], at(3))};
    RcRegistryWrite prior_unknown;
    OK(rc_registry_write_guard_begin_at(r, RC_REGISTRY_UNKNOWN, at(5), &prior_unknown));
    OK(rc_registry_declare_through(r, at(14)));
    assert(rc_registry_native_image_written(r, 100, old_parts, owners, 2, at(3)));
    const uint32_t initial_spans = r->native_projection_spans;
    r->native_projection_spans += image_span_room(r) - 1;
    assert(!rc_registry_native_image_whole_written(r, 100, holds, 2, at(3)));
    assert(rc_registry_image_binding_current(r, (RcRegistryImageBinding){100, owners[0]}));
    r->native_projection_spans = initial_spans;
    assert(rc_registry_native_image_whole_written(r, 100, holds, 2, at(3)));
    for (unsigned i = 0; i < 2; i++) {
        record(r, old_writes[i], 100, holds[i], at(3));
        assert(rc_registry_image_producer_projection_pending(r, old_writes[i], at(3),
            (RcRegistryImageBinding){100, owners[i]}));
    }
    assert(!rc_registry_native_image_has_prior_projection(r, old_parts, 2, at(4)));
    assert(rc_registry_native_image_relocate(r, 100, 101, holds, 2, at(3), at(4)) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_handoff_through(r, at(3)));
    assert(rc_registry_native_image_relocate(r, 100, 101, holds, 2, at(3), at(6)) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_cancel(r, prior_unknown));
    RcRegistryImageWriteExtent remap[] = {holds[0], holds[1]};
    remap[1].interval.mapping++;
    assert(rc_registry_native_image_relocate(r, 100, 101, remap, 2, at(3), at(6)) == RC_REGISTRY_STALE);
    assert(rc_registry_image_binding_current(r, (RcRegistryImageBinding){100, owners[0]}));
    assert(rc_registry_image_binding_current(r, (RcRegistryImageBinding){100, owners[1]}));
    assert(r->native_projection_spans == 2);
    assert(!rc_registry_native_image_has_prior_projection(r, old_parts, 2, at(6)));
    for (unsigned i = 0; i < 2; i++) {
        Writer *w = writer_of(r, old_writes[i]);
        image_position_prefix(w, 1);
        assert(w->image_positions[0].prefix_image.image == 100 && w->image_dirty == 1);
    }
    const uint32_t room = image_span_room(r);
    r->native_projection_spans += room;
    OK(rc_registry_native_image_relocate(r, 100, 101, holds, 2, at(3), at(6)));
    r->native_projection_spans -= room;
    assert(r->native_projection_spans == 2 && !r->native_image_outputs);
    for (unsigned i = 0; i < 2; i++) {
        assert(!rc_registry_image_binding_current(r, (RcRegistryImageBinding){100, owners[i]}));
        assert(rc_registry_image_binding_current(r, (RcRegistryImageBinding){101, owners[i]}));
        Writer *w = writer_of(r, old_writes[i]);
        assert(!w->image_dirty && w->image_positions[0].projected);
        image_position_prefix(w, 1);
        assert(w->image_positions[0].prefix_image.image == 101);
        // An unissued remainder cannot cancel this already completed old physical clone copy.
        assert(!rc_registry_image_producer_projection_abandon(r, old_writes[i], at(3), (RcRegistryImageBinding){100, owners[i]}, 0));
        OK(rc_registry_write_cancel(r, old_writes[i]));
    }
    RcRegistryNativeImageFragment output[4];
    uint32_t fragments;
    RcInterval demands[] = {interval(2, 100, 40, 0x4000, 90), interval(3, 200, 60, 0x4050, 91)};
    OK(rc_registry_native_image_fragments(r, demands, 2, at(6), output, 4, &fragments));
    assert(fragments == 2);
    expect_fragment(output[0], 0, 101, owners[0], old_parts[0], at(3));
    expect_fragment(output[1], 1, 101, owners[1], old_parts[1], at(3));

    RcInterval later = interval(2, 116, 8, 0x5000, 101);
    RcRegistryImageWriteExtent newer = hold(r, 200, later);
    RcRegistryWrite new_write = declare_image(r, later, at(15));
    OK(rc_registry_declare_through(r, at(16)));
    publish(r, 200, newer, &later.range, 1, at(15));
    record(r, new_write, 200, newer, at(15));
    OK(rc_registry_native_image_fragments(r, demands, 2, at(16), output, 4, &fragments));
    assert(fragments == 4);
    expect_fragment(output[0], 0, 101, owners[0], interval(2, 100, 16, 0x1000, 10), at(3));
    expect_fragment(output[1], 0, 200, newer.hold, later, at(15));
    expect_fragment(output[2], 0, 101, owners[0], interval(2, 124, 16, 0x1018, 10), at(3));
    expect_fragment(output[3], 1, 101, owners[1], old_parts[1], at(3));
    OK(rc_registry_write_abandon(r, new_write, 0));
    OK(rc_registry_native_image_fragments(r, demands, 2, at(16), output, 4, &fragments));
    assert(fragments == 2);
    rc_registry_image_hold_forget(r, owners[0]);
    assert(rc_registry_native_image_fragments(r, demands, 2, at(16), output, 4, &fragments) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_image_hold_release_extents(r, owners, 2, 0));
    assert(!r->native_projection_spans);
    rc_registry_destroy(r);
}


static void relocate_bound_recording_fate(void) {
    enum { PARTIAL, DROPPED, UNSENT, UNKNOWN, COMPLETED };
    for (int state = PARTIAL; state <= COMPLETED; ++state) {
        RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
        assert(r);
        RcInterval span = interval(2, 100, 64, 0x1000, 10);
        RcRegistryImageWriteExtent owner = hold(r, 100, span);
        RcRegistryWrite writer = declare_image(r, span, at(3));
        OK(rc_registry_declare_through(r, at(8)));
        assert(rc_registry_native_image_written(r, 100, &span, &owner.hold, 1, at(3)));
        if (state != PARTIAL) assert(rc_registry_native_image_whole_written(r, 100, &owner, 1, at(3)));
        record(r, writer, 100, owner, at(3));
        RcRegistryImageBinding source = {100, owner.hold};
        if (state == UNSENT || state == UNKNOWN)
            assert(rc_registry_image_producer_projection_abandon(r, writer, at(3), source, state == UNKNOWN));
        if (state == COMPLETED) {
            OK(rc_registry_handoff_through(r, at(3)));
            rc_registry_image_producer_native_completed(r, writer, at(3), source);
        }
        OK(rc_registry_write_cancel(r, writer));
        // The next recording can advance past a previously canceled ordinal. It does not prove the old image.
        const RcRegistryPosition successor = {2, 2};
        OK(rc_registry_declare_through(r, successor));
        OK(rc_registry_handoff_through(r, (RcRegistryPosition){2, 1}));
        RcRegistryResult result = rc_registry_native_image_relocate(r, 100, 101, &owner, 1, at(3), successor);
        assert((result == RC_REGISTRY_OK) == (state == COMPLETED));
        assert(rc_registry_image_binding_current(r, (RcRegistryImageBinding){state == COMPLETED ? 101 : 100, owner.hold}));
        assert(!rc_registry_native_image_covers(r, 100, &span, 1, successor));
        assert(rc_registry_native_image_covers(r, 101, &span, 1, successor) == (state == COMPLETED));
        rc_registry_destroy(r);
    }
}

static void relocate_padded_bound_image(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
    assert(r);
    const RcInterval extent = interval(2, 100, 64, 0x1000, 10);
    const RcInterval useful[] = {interval(2, 100, 12, 0x1000, 10), interval(2, 116, 20, 0x1010, 10)};
    const RcSourceRange spans[] = {useful[0].range, useful[1].range};
    const RcInterval unknown_padding = interval(2, 112, 4, 0x5000, 30);
    const RcRegistryImageWriteExtent owner = hold(r, 100, extent);
    RcRegistryWrite original = declare_image(r, extent, at(3));
    OK(rc_registry_declare_through(r, at(6)));
    assert(rc_registry_native_image_written(r, 100, &extent, &owner.hold, 1, at(3)));
    const RcRegistryNativeImageWrite exact = {owner, spans, 2};
    OK(rc_registry_native_image_bound_written(r, 100, &exact, 1, at(3)));
    record(r, original, 100, owner, at(3));
    RcRegistryNativeImageFragment fragments[5];
    uint32_t n = 99;
    assert(rc_registry_native_image_fragments(r, useful, 2, at(4), fragments, 5, &n) == RC_REGISTRY_BLOCKED && !n);
    assert(!rc_registry_native_image_has_prior_projection(r, useful, 2, at(4)));
    assert(rc_registry_native_image_relocate(r, 100, 101, &owner, 1, at(3), at(4)) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_handoff_through(r, at(3)));
    rc_registry_image_producer_native_completed(r, original, at(3), (RcRegistryImageBinding){100, owner.hold});
    OK(rc_registry_write_cancel(r, original));
    OK(rc_registry_native_image_relocate(r, 100, 101, &owner, 1, at(3), at(6)));
    assert(!rc_registry_image_binding_current(r, (RcRegistryImageBinding){100, owner.hold}));
    assert(rc_registry_image_binding_current(r, (RcRegistryImageBinding){101, owner.hold}));
    assert(rc_registry_native_image_covers(r, 101, useful, 2, at(6)));
    assert(!rc_registry_native_image_has_prior_projection(r, &unknown_padding, 1, at(6)));
    assert(rc_registry_native_image_fragments(r, &unknown_padding, 1, at(6), fragments, 5, &n) == RC_REGISTRY_BLOCKED && !n);
    assert(rc_registry_native_image_fragments(r, &extent, 1, at(6), fragments, 5, &n) == RC_REGISTRY_BLOCKED && !n);

    const RcInterval later = interval(2, 106, 10, 0x3000, 20);
    const RcRegistryImageWriteExtent new_owner = hold(r, 200, later);
    RcRegistryWrite new_write = declare_image(r, later, at(7));
    OK(rc_registry_declare_through(r, at(16)));
    publish(r, 200, new_owner, &later.range, 1, at(7));
    record(r, new_write, 200, new_owner, at(7));
    const RcInterval now_known = interval(2, 100, 36, 0x8000, 40);
    OK(rc_registry_native_image_fragments(r, &now_known, 1, at(8), fragments, 5, &n));
    assert(n == 3);
    expect_fragment(fragments[0], 0, 101, owner.hold, interval(2, 100, 6, 0x1000, 10), at(3));
    expect_fragment(fragments[1], 0, 200, new_owner.hold, later, at(7));
    expect_fragment(fragments[2], 0, 101, owner.hold, useful[1], at(3));
    assert(rc_registry_native_image_fragments(r, &extent, 1, at(8), fragments, 5, &n) == RC_REGISTRY_BLOCKED && !n);
    OK(rc_registry_write_cancel(r, new_write));
    assert(!rc_registry_native_image_covers(r, 101, &now_known, 1, at(10)));
    assert(rc_registry_native_image_covers(r, 101, useful, 2, at(10)));
    rc_registry_destroy(r);
}

static void later_projection_can_replace_a_handed_retired_provider(void) {
    for (int handed = 0; handed < 2; ++handed) {
        RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
        assert(r);
        const RcInterval extent = interval(6, 128, 64, 0x4000, 10);
        const RcRegistryImageWriteExtent older = hold(r, 100, extent);
        RcRegistryWrite old = declare_image(r, extent, at(3));
        OK(rc_registry_declare_through(r, at(4)));
        publish(r, 100, older, &extent.range, 1, at(3));
        record(r, old, 100, older, at(3));
        assert(rc_registry_native_image_covers(r, 100, &extent, 1, at(4)));
        if (handed) {
            OK(rc_registry_handoff_through(r, at(3)));
            OK(rc_registry_write_cancel(r, old));
        }

        // A true later whole image initialized from the prior contents has acquired its own storage.
        // Before reporting its recorded result the previous placement is no longer address-selectable.
        RcRegistryImageWriteExtent newer = hold(r, 101, extent);
        RcRegistryWrite successor = declare_image(r, extent, at(5));
        OK(rc_registry_declare_through(r, at(8)));
        OK(rc_registry_image_hold_release_extents(r, &older.hold, 1, 0));
        assert(!rc_registry_native_image_covers(r, 100, &extent, 1, at(4)));
        publish(r, 101, newer, &extent.range, 1, at(5));
        record(r, successor, 101, newer, at(5));
        assert(rc_registry_native_image_covers(r, 101, &extent, 1, at(6)) == handed);
        assert(rc_registry_stats(r).writer_foreign == 1);
        rc_registry_destroy(r);
    }
}

static void positioned_legacy_image_writes_do_not_hide_a_later_exact_provider(void) {
    for (int ordered = 0; ordered <= 1; ordered++) {
        RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
        assert(r);
        const RcInterval whole = interval(6, 0, 128, 0x2000, 17);
        const RcInterval older_part = interval(6, 0, 64, 0x2000, 17);
        const RcSourceRange meaningful = {6, 0, 120};
        const RcInterval covered = interval(6, 0, 120, 0x2000, 17);
        RcRegistryImageWriteExtent old = hold(r, 100, older_part), new_image = hold(r, 200, whole);
        const RcRegistryImageBinding old_binding = {100, old.hold}, binding = {200, new_image.hold};
        RcRegistryWrite first = declare_image(r, older_part, at(3)), exact = declare_image(r, whole, at(7));
        RcRegistryWrite later = declare_image(r, older_part, at(11));
        RcRegistryWrite uncertain = declare_image(r, older_part, at(15));
        OK(rc_registry_declare_through(r, at(18)));
        assert(!rc_registry_image_hold_recorded(r, first, binding, at(3), 1));
        assert(!rc_registry_image_hold_recorded(r, first, old_binding, at(5), 1));
        if (ordered) assert(rc_registry_image_hold_recorded(r, first, old_binding, at(3), 1));
        record(r, first, 100, old, at(3)); // actual writer, no claim about which pixels it touched
        if (ordered) assert(rc_registry_image_producer_projection_pending(r, first, at(3), old_binding));
        assert(rc_registry_image_hold_recorded(r, exact, binding, at(7), 1));
        publish(r, 200, new_image, &meaningful, 1, at(7));
        record(r, exact, 200, new_image, at(7));
        assert(rc_registry_native_image_covers(r, 200, &covered, 1, at(8)) == ordered);
        assert(!rc_registry_native_image_covers(r, 200, &whole, 1, at(8))); // physically placed padding carries no proof
        OK(rc_registry_handoff_through(r, at(7)));
        rc_registry_image_producer_native_completed(r, first, at(3), old_binding);
        rc_registry_image_producer_native_completed(r, exact, at(7), binding);
        OK(rc_registry_write_cancel(r, first));
        OK(rc_registry_write_cancel(r, exact));
        assert(rc_registry_native_image_covers(r, 200, &covered, 1, at(10)) == ordered);
        assert(!rc_registry_native_image_covers(r, 200, &covered, 1, at(12))); // unresolved possible later writer
        record(r, later, 100, old, at(11));
        assert(!rc_registry_native_image_covers(r, 200, &covered, 1, at(12))); // actual later legacy write
        if (ordered) {
            assert(rc_registry_image_producer_projection_abandon(r, later, at(11), old_binding, 0));
            OK(rc_registry_write_cancel(r, later));
            assert(rc_registry_native_image_covers(r, 200, &covered, 1, at(12)));
            // Retirement keeps the real handed order even if this older physical image never projected pixels.
            OK(rc_registry_image_hold_release_extents(r, &old.hold, 1, 0));
            assert(rc_registry_stats(r).writer_foreign == 1);
            assert(rc_registry_native_image_covers(r, 200, &covered, 1, at(12)));
            RcRegistryImageWriteExtent unknown = hold(r, 300, older_part);
            const RcRegistryImageBinding unknown_binding = {300, unknown.hold};
            assert(rc_registry_image_hold_recorded(r, uncertain, unknown_binding, at(15), 1));
            record(r, uncertain, 300, unknown, at(15));
            assert(!rc_registry_native_image_covers(r, 200, &covered, 1, at(16)));
            rc_registry_image_hold_unordered(r, 300, &unknown.hold, 1);
            assert(!rc_registry_native_image_covers(r, 200, &covered, 1, at(16)));
        }
        rc_registry_destroy(r);
    }
}

static void exact_native_fragment_refusal(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
    assert(r);
    const RcInterval whole = interval(6, 0, 128, 0x2000, 17);
    const RcInterval left = interval(6, 0, 96, 0x2000, 17);
    const RcInterval blocked = interval(6, 32, 32, 0x2020, 17);
    const RcInterval demands[] = {left, interval(6, 88, 24, 0x6010, 19)};
    RcRegistryImageWriteExtent owner = hold(r, 100, whole);
    RcRegistryWrite old = declare_image(r, whole, at(3));
    RcRegistryWrite later = declare_image(r, blocked, at(7));
    OK(rc_registry_declare_through(r, at(8)));
    RcRegistryNativeImageFragment fragments[4];
    RcRegistryNativeImageFailure failure;
    uint32_t count;
    publish(r, 100, owner, &left.range, 1, at(3));
    assert(rc_registry_native_image_fragments_checked(r, &left, 1, at(6), fragments, 4, &count, &failure) ==
           RC_REGISTRY_BLOCKED && !count && failure.gate == RC_NATIVE_IMAGE_READ_TENTATIVE);
    assert(failure.selected.image == 100 && failure.selected.hold.id == owner.hold.id && failure.selected_output.ordinal == 3);
    record(r, old, 100, owner, at(3));
    uint64_t authority = rc_registry_authority_epoch(r);
    assert(rc_registry_native_image_fragments_checked(r, demands, 2, at(6), fragments, 4, &count, &failure) ==
           RC_REGISTRY_BLOCKED && !count && failure.gate == RC_NATIVE_IMAGE_READ_NO_PRODUCER);
    assert(failure.demand == 1 && failure.interval.address == 0x6018 && failure.interval.mapping == 19 &&
           failure.interval.range.offset == 96 && failure.interval.range.size == 16 && !failure.selected.image &&
           !failure.blocker.id && rc_registry_authority_epoch(r) == authority);

    assert(rc_registry_native_image_fragments_checked(r, &left, 1, at(8), fragments, 4, &count, &failure) ==
           RC_REGISTRY_BLOCKED && !count && failure.gate == RC_NATIVE_IMAGE_READ_BLOCKED);
    assert(failure.cause == RC_NATIVE_IMAGE_BLOCK_PENDING_OUTPUT && failure.blocker.id == later.id &&
           failure.blocking_output.ordinal == 7 && failure.blocking_interval.range.offset == 32 &&
           failure.blocking_interval.range.size == 32 && failure.selected.hold.id == owner.hold.id &&
           failure.selected_output.ordinal == 3);
    OK(rc_registry_write_cancel(r, later));
    OK(rc_registry_native_image_fragments_checked(r, &left, 1, at(8), fragments, 4, &count, &failure));
    assert(count == 1 && failure.gate == RC_NATIVE_IMAGE_READ_OK && !failure.blocker.id);
    rc_registry_destroy(r);
}

static void ordered_bound_snapshot_keeps_registered_footprint(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
    assert(r);
    const RcInterval range = interval(9, 128, 64, 0x4000, 17);
    const RcInterval covered = interval(9, 128, 48, 0x5010, 18);
    const RcInterval padding = interval(9, 176, 16, 0x5040, 18);
    RcRegistryImageWriteExtent exact = hold(r, 100, range);
    RcRegistryWrite written = declare_image(r, range, at(3));
    RcRegistryWrite pending = declare_image(r, covered, at(7));
    OK(rc_registry_declare_through(r, at(12)));
    assert(rc_registry_native_image_written(r, 100, &range, &exact.hold, 1, at(3)));
    const RcRegistryNativeImageWrite write = {exact, &covered.range, 1};
    OK(rc_registry_native_image_bound_written(r, 100, &write, 1, at(3)));
    RcRegistryNativeImageFragment fragment;
    RcRegistryNativeImageFailure failure;
    uint32_t count;
    assert(rc_registry_native_image_snapshot_fragments(r, &covered, 1, at(4), &fragment, 1, &count, &failure) ==
           RC_REGISTRY_BLOCKED && failure.gate == RC_NATIVE_IMAGE_READ_TENTATIVE);
    record(r, written, 100, exact, at(3));
    OK(rc_registry_native_image_snapshot_fragments(r, &covered, 1, at(6), &fragment, 1, &count, &failure));
    assert(count == 1 && fragment.binding.image == 100 && fragment.binding.hold.id == exact.hold.id &&
           fragment.interval.address == 0x4000 && fragment.interval.mapping == 17 && !failure.gate);
    assert(rc_registry_native_image_fragments_checked(r, &covered, 1, at(6), &fragment, 1, &count, &failure) ==
           RC_REGISTRY_BLOCKED && failure.gate == RC_NATIVE_IMAGE_READ_BOUND);
    assert(rc_registry_native_image_snapshot_fragments(r, &padding, 1, at(6), &fragment, 1, &count, &failure) ==
           RC_REGISTRY_BLOCKED && failure.gate == RC_NATIVE_IMAGE_READ_NO_PRODUCER && !count);
    assert(rc_registry_native_image_snapshot_fragments(r, &covered, 1, at(8), &fragment, 1, &count, &failure) ==
           RC_REGISTRY_BLOCKED && failure.blocker.id == pending.id);
    OK(rc_registry_write_cancel(r, pending));
    OK(rc_registry_native_image_snapshot_fragments(r, &covered, 1, at(8), &fragment, 1, &count, &failure));
    assert(rc_registry_image_producer_projection_abandon(r, written, at(3), (RcRegistryImageBinding){100, exact.hold}, 0));
    assert(rc_registry_native_image_snapshot_fragments(r, &covered, 1, at(8), &fragment, 1, &count, &failure) ==
           RC_REGISTRY_BLOCKED && !count);
    rc_registry_destroy(r);
}

static void padded_bound_writer_leaves_older_independent_bytes_current(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
    assert(r);
    const RcInterval older = interval(5, 0, 128, 0x1000, 10);
    const RcInterval newer = interval(5, 0, 64, 0x3000, 20);
    const RcSourceRange meaningful = {5, 0, 48};
    const RcRegistryImageWriteExtent a = hold(r, 100, older), b = hold(r, 200, newer);
    RcRegistryWrite a_claim = declare_image(r, older, at(3)), b_claim = declare_image(r, newer, at(5));
    RcRegistryWrite later = declare_image(r, newer, at(7));
    OK(rc_registry_declare_through(r, at(12)));
    publish(r, 100, a, &older.range, 1, at(3));
    record(r, a_claim, 100, a, at(3));
    assert(rc_registry_native_image_written(r, 200, &newer, &b.hold, 1, at(5)));
    const RcRegistryNativeImageWrite write = {b, &meaningful, 1};
    OK(rc_registry_native_image_bound_written(r, 200, &write, 1, at(5)));
    record(r, b_claim, 200, b, at(5));
    RcRegistryNativeImageFragment fragments[3];
    RcRegistryNativeImageFailure failure;
    uint32_t count;
    OK(rc_registry_native_image_snapshot_fragments(r, &older, 1, at(6), fragments, 3, &count, &failure));
    assert(count == 2 && !failure.gate);
    expect_fragment(fragments[0], 0, 200, b.hold, interval(5,0,48,0x3000,20), at(5));
    expect_fragment(fragments[1], 0, 100, a.hold, interval(5,48,80,0x1030,10), at(3));
    assert(rc_registry_native_image_written(r, 200, &newer, &b.hold, 1, at(7)));
    record(r, later, 200, b, at(7));
    assert(rc_registry_native_image_snapshot_fragments(r, &older, 1, at(8), fragments, 3, &count, &failure) ==
           RC_REGISTRY_BLOCKED && !count);
    rc_registry_destroy(r);
}

static void clear_and_copy_keep_their_exact_same_image_planes(void) {
    for (int clear_proved = 0; clear_proved <= 1; ++clear_proved) {
        RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
        assert(r);
        const RcInterval place = interval(9, 0, 512, 0x1000, 17);
        const RcInterval read = interval(9, 64, 96, 0x5000, 18);
        const RcInterval hole = interval(9, 160, 32, 0x5060, 18);
        const RcInterval defined_prior = interval(9, 192, 32, 0x5080, 18);
        const RcRegistryImageWriteExtent older = hold(r, 100, defined_prior), selected = hold(r, 200, place);
        const RcRegistryWrite older_effect = declare_image(r, defined_prior, at(3)),
            clear = declare_image(r, place, at(5)), copy = declare_image(r, place, at(7));
        const RcSourceRange clear_plane = {9, 0, 160}, copied = {9, 64, 32};
        OK(rc_registry_declare_through(r, at(16)));
        publish(r, 100, older, &defined_prior.range, 1, at(3));
        record(r, older_effect, 100, older, at(3));
        const RcRegistryImageBinding binding = {200, selected.hold};
        assert(rc_registry_image_hold_recorded(r, clear, binding, at(5), 1));
        if (clear_proved) publish(r, 200, selected, &clear_plane, 1, at(5));
        record(r, clear, 200, selected, at(5));
        publish(r, 200, selected, &copied, 1, at(7));
        record(r, copy, 200, selected, at(7));
        OK(rc_registry_handoff_through(r, at(8)));
        rc_registry_image_producer_native_completed(r, clear, at(5), binding);
        OK(rc_registry_write_cancel(r, older_effect));
        OK(rc_registry_write_cancel(r, clear));
        OK(rc_registry_write_cancel(r, copy));
        RcRegistryNativeImageFailure failure;
        RcRegistryNativeImageFragment fragments[4];
        uint32_t count;
        RcRegistryResult got = rc_registry_native_image_snapshot_fragments(r, &read, 1, at(10), fragments, 4, &count, &failure);
        if (clear_proved) {
            assert(got == RC_REGISTRY_OK && count == 2);
            expect_fragment(fragments[0], 0, 200, selected.hold, interval(9, 64, 32, 0x1040, 17), at(7));
            expect_fragment(fragments[1], 0, 200, selected.hold, interval(9, 96, 64, 0x1060, 17), at(5));
            OK(rc_registry_native_image_snapshot_fragments(r, &defined_prior, 1, at(10), fragments, 4, &count, &failure));
            expect_fragment(fragments[0], 0, 100, older.hold, defined_prior, at(3));
        } else {
            assert(got == RC_REGISTRY_BLOCKED && !count && failure.gate == RC_NATIVE_IMAGE_READ_NO_PRODUCER &&
                failure.cause == RC_NATIVE_IMAGE_BLOCK_UNPROJECTED && failure.blocking_output.ordinal == 5);
        }
        assert(rc_registry_native_image_snapshot_fragments(r, &hole, 1, at(10), fragments, 4, &count, &failure) ==
            RC_REGISTRY_BLOCKED && !count && failure.gate == RC_NATIVE_IMAGE_READ_NO_PRODUCER);
        rc_registry_destroy(r);
    }
}

static void mixed_snapshot_uses_only_exact_current_providers(void) {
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
    // A fixed physical pool publishes its allocation once and has no mirror generation.
    const RcRegistryBufferSpan baseline = {demand, {20, 0, 512}};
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
           fragment.fragment.output.ordinal == 5 && fragment.native_buffer.allocation == 20 &&
           fragment.native_buffer.incarnation == 0 && fragment.native_buffer.offset == 512);
    OK(rc_registry_handoff_through(r, at(7)));
    OK(rc_registry_write_submit(r, typed, 1));
    OK(rc_registry_write_complete(r, typed, 0));
    OK(rc_registry_write_cancel(r, clear));
    OK(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &baseline, 1, at(8), &fragment, 1, &count, &failure));
    assert(count == 1 && fragment.fragment.output.ordinal == 5 && fragment.native_buffer.offset == 512);
    // New native placement or mapping cannot see the old fixed-pool writer.
    RcRegistryBufferSpan replaced = baseline;
    replaced.native.allocation++;
    assert(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &replaced, 1, at(8), &fragment, 1, &count, &failure) ==
        RC_REGISTRY_BLOCKED && !count && failure.blocker.id == typed.id);
    replaced = baseline;
    replaced.native.incarnation++;
    assert(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &replaced, 1, at(8), &fragment, 1, &count, &failure) ==
        RC_REGISTRY_BLOCKED && !count && failure.blocker.id == typed.id);
    replaced = baseline;
    replaced.interval.mapping++;
    assert(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &replaced, 1, at(8), &fragment, 1, &count, &failure) ==
        RC_REGISTRY_BLOCKED && !count);
    replaced = baseline;
    replaced.native.allocation = 0;
    assert(rc_registry_native_image_snapshot_mixed(r, &demand, 1, &replaced, 1, at(8), &fragment, 1, &count, &failure) ==
        RC_REGISTRY_INVALID && !count);
    rc_registry_destroy(r);
}


static void mixed_snapshot_partitions_affine_baselines_per_demand(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
    assert(r);
    const RcInterval prior = interval(9, 0, 64, 0x1000, 17);
    const RcInterval demands[] = {interval(9, 48, 8, 0x5030, 18), interval(9, 0, 64, 0x5000, 18)};
    const RcSourceRange image_bytes = {9, 16, 16};
    const RcRegistryImageWriteExtent image = hold(r, 100, prior);
    RcRegistryWrite draw = declare_image(r, prior, at(3));
    OK(rc_registry_declare_through(r, at(12)));
    publish(r, 100, image, &image_bytes, 1, at(3));
    record(r, draw, 100, image, at(3));

    RcRegistryBufferSpan baselines[] = {
        {interval(9, 32, 32, 0x5020, 18), {20, 2, 544}},
        {interval(9, 0, 16, 0x5000, 18), {20, 2, 512}},
        {interval(9, 12, 12, 0x500c, 18), {20, 2, 524}},
    };
    RcRegistryNativeImageFailure failure;
    RcRegistryNativeImageSnapshotFragment fragments[5];
    uint32_t count;
    OK(rc_registry_native_image_snapshot_mixed(r, demands, 2, baselines, 2, at(4), fragments, 5, &count, &failure));
    assert(count == 4 && fragments[0].fragment.demand == 0 && fragments[0].native_buffer.offset == 560);
    assert(fragments[1].fragment.demand == 1 && fragments[1].baseline == 1 &&
        fragments[1].native_buffer.offset == 512 && fragments[1].fragment.interval.range.size == 16);
    expect_fragment(fragments[2].fragment, 1, 100, image.hold, interval(9, 16, 16, 0x1010, 17), at(3));
    assert(fragments[3].fragment.demand == 1 && fragments[3].baseline == 0 &&
        fragments[3].native_buffer.offset == 544 && fragments[3].fragment.interval.range.size == 32);

    // Equivalent overlapping certificates are safe and a real image wins over the older baseline.
    OK(rc_registry_native_image_snapshot_mixed(r, demands, 2, baselines, 3, at(4), fragments, 5, &count, &failure));
    assert(count == 4 && fragments[1].fragment.interval.range.size == 16);
    baselines[2].native.offset += 4;
    assert(rc_registry_native_image_snapshot_mixed(r, demands, 2, baselines, 3, at(4), fragments, 5, &count, &failure) ==
        RC_REGISTRY_BLOCKED && !count && failure.demand == 1 &&
        failure.interval.range.offset == 12 && failure.interval.range.size == 4);

    // A base shifted in VA is a different affine mapping, even over the same backing/mapping ids.
    baselines[1].interval.address += 4;
    assert(rc_registry_native_image_snapshot_mixed(r, demands, 2, baselines, 2, at(4), fragments, 5, &count, &failure) ==
        RC_REGISTRY_BLOCKED && !count && failure.demand == 1 && failure.interval.range.offset == 0);
    rc_registry_destroy(r);
}

static void raw_buffer_observes_independent_image_authority(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){12, 16, 4});
    assert(r);
    const RcInterval place = interval(9, 0, 64, 0x1000, 17);
    const RcInterval raw = interval(9, 0, 16, 0x5000, 20);
    const RcInterval texture = interval(9, 16, 16, 0x5010, 20);
    const RcRegistryImageWriteExtent image = hold(r, 100, place);
    const RcRegistryWrite write = declare_image(r, place, at(3));
    OK(rc_registry_declare_through(r, at(8)));
    assert(!rc_registry_native_image_buffer_requires_coverage(r, &texture, 1, at(2)));
    publish(r, 100, image, &texture.range, 1, at(3));
    record(r, write, 100, image, at(3));
    assert(!rc_registry_native_image_buffer_requires_coverage(r, &raw, 1, at(4)));
    assert(rc_registry_native_image_buffer_requires_coverage(r, &texture, 1, at(4)));
    OK(rc_registry_handoff_through(r, at(3)));
    OK(rc_registry_write_submit(r, write, 1));
    rc_registry_image_producer_native_completed(r, write, at(3), (RcRegistryImageBinding){100,image.hold});
    OK(rc_registry_write_complete_effects(r, write, NULL, 0, NULL, 0));
    OK(rc_registry_image_hold_release_extents(r, &image.hold, 1, 0));
    assert(!rc_registry_native_image_has_prior_projection(r, &texture, 1, at(6)));
    assert(rc_registry_native_image_buffer_requires_coverage(r, &texture, 1, at(6)));
    const RcRegistryBufferSpan old = {texture,{33,0,16}};
    RcRegistryNativeImageSnapshotFragment fragment;
    uint32_t count;
    assert(rc_registry_native_image_snapshot_mixed(r, &texture, 1, &old, 1, at(6), &fragment, 1, &count, NULL) ==
        RC_REGISTRY_BLOCKED && !count);
    rc_registry_destroy(r);
}

static void image_coverage_at_inclusive_handed_frontier(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){12, 16, 4});
    assert(r);
    const RcInterval place = interval(9, 0, 64, 0x1000, 17);
    const RcInterval second = interval(9, 0, 64, 0x3000, 19);
    const RcInterval center = interval(9, 16, 16, 0x5010, 20);
    const RcInterval whole = interval(9, 0, 64, 0x5000, 20);
    const RcRegistryImageWriteExtent old = hold(r, 100, place), newer = hold(r, 200, second);
    const RcRegistryWrite first = declare_image(r, place, at(3)), update = declare_image(r, second, at(9));
    OK(rc_registry_declare_through(r, at(12)));
    publish(r, 100, old, &place.range, 1, at(3));
    publish(r, 200, newer, &center.range, 1, at(9));
    record(r, first, 100, old, at(3));
    record(r, update, 200, newer, at(9));
    assert(!rc_registry_native_image_covers_handed(r, 100, &whole, 1));
    OK(rc_registry_handoff_through(r, at(3)));
    assert(rc_registry_native_image_covers_handed(r, 100, &whole, 1));
    assert(!rc_registry_native_image_covers_handed(r, 200, &center, 1));
    OK(rc_registry_write_submit(r, first, 1));
    assert(rc_registry_native_image_covers_handed(r, 100, &whole, 1));
    rc_registry_image_producer_native_completed(r, first, at(3),
        (RcRegistryImageBinding){100, old.hold});
    OK(rc_registry_write_complete_effects(r, first, NULL, 0, NULL, 0));
    assert(rc_registry_native_image_covers_handed(r, 100, &whole, 1));
    OK(rc_registry_handoff_through(r, at(9)));
    assert(rc_registry_native_image_covers_handed(r, 200, &center, 1));
    assert(!rc_registry_native_image_covers_handed(r, 100, &whole, 1));
    assert(!rc_registry_native_image_covers_handed(r, 200, &whole, 1));
    OK(rc_registry_write_submit(r, update, 1));
    rc_registry_image_producer_native_completed(r, update, at(9),
        (RcRegistryImageBinding){200, newer.hold});
    OK(rc_registry_write_complete_effects(r, update, NULL, 0, NULL, 0));
    assert(rc_registry_native_image_covers_handed(r, 200, &center, 1));
    rc_registry_destroy(r);

    r = rc_registry_create((RcRegistryConfig){12, 16, 4});
    assert(r);
    const RcRegistryImageWriteExtent physical = hold(r, 300, place);
    const RcRegistryWrite write = declare_image(r, place, at(3));
    const RcRegistryNativeImageWrite exact = {physical, &center.range, 1};
    OK(rc_registry_declare_through(r, at(6)));
    assert(rc_registry_native_image_written(r, 300, &place, &physical.hold, 1, at(3)));
    OK(rc_registry_native_image_bound_written(r, 300, &exact, 1, at(3)));
    record(r, write, 300, physical, at(3));
    OK(rc_registry_handoff_through(r, at(3)));
    assert(rc_registry_native_image_covers_handed(r, 300, &center, 1));
    assert(!rc_registry_native_image_covers_handed(r, 300, &whole, 1));
    rc_registry_destroy(r);
}

static void retired_image_stays_a_provider_until_completed_supersession(void) {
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

int main(void) {
    retired_independent_image_preserves_exact_padding();
    retired_image_stays_a_provider_until_completed_supersession();
    independent_footprint_admission_is_atomic();
    raw_buffer_observes_independent_image_authority();
    image_coverage_at_inclusive_handed_frontier();
    mixed_snapshot_uses_only_exact_current_providers();
    mixed_snapshot_does_not_use_raw_padding_under_bound_image();
    mixed_snapshot_partitions_affine_baselines_per_demand();
    clear_and_copy_keep_their_exact_same_image_planes();
    padded_bound_writer_leaves_older_independent_bytes_current();
    ordered_bound_snapshot_keeps_registered_footprint();
    exact_native_fragment_refusal();
    positioned_legacy_image_writes_do_not_hide_a_later_exact_provider();
    later_projection_can_replace_a_handed_retired_provider();
    relocate_whole_bound_image();
    relocate_padded_bound_image();
    relocate_bound_recording_fate();
    latest_exact_sparse_alias();
    canceled_and_settled_writes();
    contradictory_output_cannot_be_proved_after_handoff();
    unprojected_actual_output_survives_claim_retirement();
    exact_fragment_capacity();
    puts("native image fragments: ordered sparse alias winners, physical lifetime, cancellation, overwrite and bounded coverage passed");
    return 0;
}
