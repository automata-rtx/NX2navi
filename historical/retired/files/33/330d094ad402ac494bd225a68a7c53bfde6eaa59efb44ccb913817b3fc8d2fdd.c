#include <assert.h>
#include <stdio.h>

#define RC_REGISTRY_SINGLE_THREADED 1
#include "resource_core_registry.c"

#define OK(expression) assert((expression) == RC_REGISTRY_OK)

static RcRegistryPosition at(uint64_t ordinal) {
    return (RcRegistryPosition){1, ordinal};
}

static RcRegistryImageBinding exact_image(RcRegistry *r, RcInterval interval, uint64_t image,
    RcRegistryImageMemory actual) {
    RcRegistryImageBinding binding = {image, {0}};
    OK(rc_registry_image_hold_begin_extents(r, image, &interval, 1, &binding.hold));
    assert(rc_registry_image_memory(r, binding, actual));
    return binding;
}

static void physical_cuts(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 8});
    assert(r);
    const RcInterval logical = {0x8000010000, 4, {2, 0x10000, 0x10000}};
    const RcRegistryImageMemory site = {42, 0x20000, 0x10000};
    const RcRegistryNativeRecording prefix = {1, 0x4242}, tail = {2, 0x4300};
    const RcRegistryImageBinding native = exact_image(r, logical, 100, site);
    const RcRegistryImageBinding independent = exact_image(r, logical, 200,
        (RcRegistryImageMemory){42, 0x40000, 0x10000});
    RcRegistryWrite other, raw, guard;
    OK(rc_registry_write_begin_at(r, logical.range, RC_REGISTRY_IMAGE, at(5), &other));
    OK(rc_registry_image_producer_add(r, other, at(5)));
    OK(rc_registry_write_begin_at(r, (RcSourceRange){2, 0x10200, 256}, RC_REGISTRY_BUFFER, at(7), &raw));
    OK(rc_registry_write_guard_begin_at(r, RC_REGISTRY_UNKNOWN, (RcRegistryPosition){2, 5}, &guard));
    assert(!rc_registry_image_memory(r, native, (RcRegistryImageMemory){42, 0x40000, 0x10000}));
    OK(rc_registry_declare_through(r, (RcRegistryPosition){2, 12}));
    assert(rc_registry_placed_image_written(r, native, logical, at(3), 1));
    assert(rc_registry_native_attachment_write(r, native, 15, at(3), prefix, 1));
    assert(!rc_registry_native_image_read_current(r, native.image, &logical, &native.hold, 1, at(3), at(4)));
    assert(rc_registry_placed_image_read_current(r, native, logical, at(3), at(3), at(4), 0));

    assert(!rc_registry_placed_image_read_current(r, native, logical, at(3), at(3), at(6), 0));
    OK(rc_registry_image_producer_resolve(r, other, at(5), &independent, 0));
    assert(rc_registry_placed_image_read_current(r, native, logical, at(3), at(3), at(6), 0));

    assert(rc_registry_placed_image_read_current(r, native, logical, at(3), at(3), at(6), 0));
    assert(rc_registry_placed_image_written(r, native, logical, at(9), 0));
    assert(rc_registry_placed_attachment_advance(r, native, 15, at(9), tail, at(3)));
    assert(!rc_registry_placed_image_read_current(r, native, logical, at(9), at(3), at(10), 0));
    OK(rc_registry_write_cancel(r, raw));
    assert(rc_registry_placed_image_read_current(r, native, logical, at(9), at(3), at(10), 0));

    const RcRegistryPosition later = {2, 2};
    assert(!rc_registry_placed_image_read_current(r, native, logical, at(9), at(3), later, 0));
    assert(rc_registry_placed_image_read_current(r, native, logical, at(9), at(3), later, 1));
    RcRegistryNativeAttachment version;
    assert(rc_registry_placed_image_version(r, native, 15, later, &version));
    assert(version.recording.part == 2 && version.initialized.ordinal == 3);
    rc_registry_native_attachment_finish(r, native, tail.part, 0);
    assert(!rc_registry_placed_image_version(r, native, 15, later, &version));

    assert(!rc_registry_placed_image_read_current(r, native, logical, at(9), at(3), (RcRegistryPosition){2, 6}, 1));
    OK(rc_registry_write_cancel(r, guard));
    assert(rc_registry_placed_image_written(r, native, logical, at(13), 0));
    assert(rc_registry_placed_attachment_advance(r, native, 15, at(13), tail, (RcRegistryPosition){0}));
    assert(rc_registry_placed_image_version(r, native, 15, later, &version));
    assert(!rc_registry_position_valid(version.initialized));
    assert(!rc_registry_native_image_covers(r, native.image, &logical, 1, later));

    const RcRegistryImageBinding alias = exact_image(r, logical, 300,
        (RcRegistryImageMemory){42, 0x20400, 0x10000});
    assert(!rc_registry_placed_image_read_current(r, native, logical, at(13), at(3), later, 1));
    OK(rc_registry_image_hold_release_extents(r, &alias.hold, 1, 0));
    assert(!rc_registry_placed_image_read_current(r, native, logical, at(13), at(3), later, 1));
    rc_registry_destroy(r);
}

int main(void) {
    physical_cuts();
    puts("Physical image range, ordered alias, opaque definedness and native-only coverage checks passed");
    return 0;
}
