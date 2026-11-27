#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t capture, addr, size, align; uint32_t region, reserved; } VkUsnapLease;
typedef struct { uint64_t buffer, offset, range; } VkDescriptorBufferInfo;
#define rt_log(...) ((void)printf(__VA_ARGS__), (void)puts(""))

#include "../source/runtime/ubo_capture_shadow.inc"

int main(void) {
    UboCaptureWitness read = {
        .lease = {.capture = 2, .addr = 0x1000, .size = 256, .align = 32, .region = 3},
        .descriptor = {.buffer = 5, .offset = 64, .range = 256},
        .at = {.scene = 10, .ordinal = 30},
        .owner = 9, .authority = 21, .ordered = 18, .mapping = 3, .protection = 4,
        .observed_bytes = 12, .scope = 49,
    };
    unsigned selected = 0;
    for (unsigned i = 1; i <= 16384; ++i) {
        RcRegistryPosition a = {.scene = i, .ordinal = 30}, b = {.scene = i, .ordinal = 68};
        const unsigned slot = ubo_capture_bucket(&read.lease, a);
        assert(slot == ubo_capture_bucket(&read.lease, b));
        selected += slot < 128;
    }
    assert(selected > 50 && selected < 225);
    ubo_capture_observe(0, &read, 10);
    ubo_capture_observe(0, &read, 12);
    assert(ubo_capture_totals.same_cut == 1 && ubo_capture_totals.same_cut_ns == 12);
    assert(ubo_capture_totals.stable_same_cut == 1);
    read.at.ordinal++;
    ubo_capture_observe(0, &read, 15);
    assert(ubo_capture_totals.forward == 1 && ubo_capture_totals.forward_ns == 15);
    assert(ubo_capture_totals.stable_both == 1 && ubo_capture_totals.stable_both_ns == 15);
    read.at.ordinal++;
    read.authority++;
    ubo_capture_observe(0, &read, 20);
    assert(ubo_capture_totals.stable_authority == 1 && ubo_capture_totals.stable_ordered == 2);
    assert(ubo_capture_totals.stable_watermarks == 2 && ubo_capture_totals.stable_both == 1);
    read.owner++;
    ubo_capture_observe(0, &read, 21);
    assert(ubo_capture_totals.previous_owner == 1);
    read.descriptor.offset++;
    ubo_capture_observe(0, &read, 22);
    assert(ubo_capture_totals.collisions == 1);
    read.at.ordinal++;
    read.observed_bytes = 0;
    ubo_capture_observe(0, &read, 25);
    assert(ubo_capture_totals.unknown_bytes == 1 && ubo_capture_totals.stable_both == 1);
    read.at.scene++;
    ubo_capture_observe(0, &read, 27);
    assert(ubo_capture_totals.collisions == 1 && ubo_capture_totals.adopted == 8);
    ubo_capture_totals.checks = 9;
    ubo_capture_report(60);
    assert(ubo_capture_totals.frame == 60 && ubo_capture_totals.checks == 0);
    return 0;
}
