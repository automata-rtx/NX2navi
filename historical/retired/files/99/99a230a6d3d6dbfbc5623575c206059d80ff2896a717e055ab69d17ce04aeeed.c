#include <assert.h>
#include <stdio.h>

#define RC_REGISTRY_SINGLE_THREADED 1
#include <string.h>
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
    uint32_t before = r->native_projection_spans;
    r->native_projection_spans += image_span_room(r) - 1;
    assert(rc_registry_native_image_relocate(r, 100, 101, holds, 2, at(3), at(6)) == RC_REGISTRY_CAPACITY);
    r->native_projection_spans = before;
    assert(!rc_registry_native_image_has_prior_projection(r, old_parts, 2, at(6)));
    for (unsigned i = 0; i < 2; i++) {
        Writer *w = writer_of(r, old_writes[i]);
        image_position_prefix(w, 1);
        assert(w->image_positions[0].prefix_image.image == 100 && w->image_dirty == 1);
    }
    OK(rc_registry_native_image_relocate(r, 100, 101, holds, 2, at(3), at(6)));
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

int main(void) {
    relocate_whole_bound_image();
    relocate_bound_recording_fate();
    latest_exact_sparse_alias();
    canceled_and_settled_writes();
    contradictory_output_cannot_be_proved_after_handoff();
    unprojected_actual_output_survives_claim_retirement();
    exact_fragment_capacity();
    puts("native image fragments: ordered sparse alias winners, physical lifetime, cancellation, overwrite and bounded coverage passed");
    return 0;
}
