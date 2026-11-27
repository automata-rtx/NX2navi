#include "resource_core_registry.h"
#include <assert.h>

int main(void) {
    RcRegistry *registry = rc_registry_create((RcRegistryConfig){24, 48, 4});
    assert(registry);
    const RcInterval original = {0x8000021600ull, 4, {2, 0x21600, 4096}};
    const RcRegistryNativeRecording first = {11, 0x6100}, second = {12, 0x6100}, other = {11, 0x4200};
    const RcRegistryPosition seed = {10, 3}, read = {10, 4}, changed = {10, 5}, next = {11, 2};
    RcRegistryImageBinding a = {94, {0}}, b = {95, {0}};
    RcRegistryNativeAttachment got;
    assert(rc_registry_image_hold_begin_extents(registry, a.image, &original, 1, &a.hold) == RC_REGISTRY_OK);
    assert(rc_registry_image_hold_begin_extents(registry, b.image, &original, 1, &b.hold) == RC_REGISTRY_OK);
    assert(!rc_registry_native_attachment_write(registry, a, 23, seed, first, 0));
    assert(rc_registry_native_attachment_write(registry, a, 23, seed, first, 1));
    assert(rc_registry_native_attachment_read(registry, a, 23, read, first, &got));
    const uint64_t version = got.version;
    assert(!got.completed && got.initialized.ordinal == 3 && got.output.ordinal == 3);
    assert(!rc_registry_native_attachment_read(registry, a, 23, read, other, &got));
    assert(!rc_registry_native_attachment_read(registry, a, 23, next, second, &got));
    assert(!rc_registry_native_attachment_read(registry, a, 24, read, first, &got));
    assert(!rc_registry_native_attachment_read(registry, b, 23, read, first, &got));
    assert(rc_registry_native_attachment_write(registry, a, 23, changed, first, 0));
    assert(rc_registry_native_attachment_read(registry, a, 23, next, first, &got));
    assert(got.version != version && got.initialized.ordinal == 3 && got.output.ordinal == 5);
    rc_registry_native_attachment_finish(registry, a, second.part, 1);
    assert(!rc_registry_native_attachment_read(registry, a, 23, next, second, &got));
    RcRegistryWrite raw;
    assert(rc_registry_write_guard_begin_reason_at(registry, RC_REGISTRY_UNKNOWN, (RcRegistryPosition){10, 7},
               RC_REGISTRY_GUARD_COMMAND_OPAQUE, &raw) == RC_REGISTRY_OK);
    assert(rc_registry_write_guard_accumulate(registry, raw) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry, next) == RC_REGISTRY_OK);
    assert(rc_registry_read_range_at(registry, original.range, next) == RC_REGISTRY_BLOCKED);
    rc_registry_native_attachment_finish(registry, a, first.part, 1);
    assert(rc_registry_native_attachment_read(registry, a, 23, next, second, &got));
    assert(got.completed && got.recording.part == first.part);
    assert(rc_registry_native_attachment_write(registry, a, 23, (RcRegistryPosition){11,3}, second, 0));
    rc_registry_native_attachment_finish(registry, a, first.part, 1);
    assert(!rc_registry_native_attachment_read(registry, a, 23, (RcRegistryPosition){12,2}, first, &got));
    rc_registry_native_attachment_finish(registry, a, second.part, 0);
    assert(!rc_registry_native_attachment_read(registry, a, 23, (RcRegistryPosition){12,2}, second, &got));
    assert(rc_registry_native_attachment_write(registry, a, 23, (RcRegistryPosition){12,3}, second, 1));
    rc_registry_native_attachment_discard(registry, a);
    assert(!rc_registry_native_attachment_read(registry, a, 23, (RcRegistryPosition){12,4}, second, &got));
    assert(rc_registry_native_attachment_write(registry, a, 23, (RcRegistryPosition){12,5}, second, 1));
    RcRegistryImageBinding stale = a;
    assert(rc_registry_image_hold_release_extents(registry, &a.hold, 1, 0) == RC_REGISTRY_OK);
    assert(rc_registry_image_hold_begin_extents(registry, a.image, &original, 1, &a.hold) == RC_REGISTRY_OK);
    assert(a.hold.id != stale.hold.id);
    assert(!rc_registry_native_attachment_read(registry, stale, 23, (RcRegistryPosition){12,6}, second, &got));
    assert(!rc_registry_native_attachment_read(registry, a, 24, (RcRegistryPosition){12,6}, second, &got));
    rc_registry_destroy(registry);
}
