#include "resource_core_registry.h"

enum { WRITER_BURST = 12416, WRITER_LANES = 512, WRITER_STRIDE = 16 };
static struct {
    int active, cancel;
    uint64_t automatic_progress_point, explicit_cut_point, initial_scene;
    uint32_t before_tail_writers, pending_before_tail;
} writer_probe;

int focused_writer_progress_active(void) { return writer_probe.active; }

int focused_writer_before_tail(uint32_t fill) {
    return writer_probe.active && fill == UINT32_C(0x61616161);
}
void focused_writer_record_progress(uint64_t scene, uint64_t last_point, uint64_t cut_point) {
    writer_probe.initial_scene = scene;
    writer_probe.automatic_progress_point = last_point;
    writer_probe.explicit_cut_point = cut_point;
    RcRegistryStats stats = rc_registry_stats(rc_registry_runtime());
    writer_probe.before_tail_writers = stats.writers;
    writer_probe.pending_before_tail = stats.writer_pending;
}
int focused_writer_abandon_tail(int recorded) {
    return writer_probe.active && writer_probe.cancel ? 0 : recorded;
}

static uint8_t *focused_writer_fill(uint8_t *end, uint64_t address, uint64_t bytes, uint32_t value) {
    const p_clear_buf op = {address, bytes, value, 0};
    return put(end, OP_CLEAR_BUF, &op, sizeof op);
}

static int focused_writer_probe(const GfxBackend *b, uint8_t *guest, int cancel) {
    pool_t cpu = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
                  .game_mem = guest + 0x800000, .size = 0x100000};
    pool_t device = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0xA00000,
                  .game_mem = guest + 0xA00000, .size = 0x100000};
    CHECK(b->pool_init(&cpu) && b->pool_init(&device), "initialize distinct original pools");
    const uint64_t address = (uintptr_t)device.mem + 0x8000;
    const uint64_t dst = (uintptr_t)cpu.mem + 0x4000;
    const uint64_t bytes = WRITER_LANES * WRITER_STRIDE;
    _Alignas(8) uint8_t short_ops[256];
    memset((void *)(uintptr_t)address, 0xd4, bytes);
    b->guest_written(address, bytes);
    CHECK(vk_mem_mirror_probe(address), "initialize actual mirrored writable storage");
    VkMemSpan actual;
    CHECK(vk_mem_resolve(address, bytes, &actual), "resolve the mirrored writing carrier");
    vk_mem_use(&actual);
    CHECK(vk_mem_guest_twin(&actual), "the actual mirrored fills also address the guest twin");

    const RcRegistryStats before = rc_registry_stats(rc_registry_runtime());
    uint8_t *stream = calloc(WRITER_BURST + 8, 64);
    CHECK(stream, "allocate bounded fixture commands");
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    for (unsigned i = 0; i < WRITER_BURST; i++)
        end = focused_writer_fill(end, address + i % WRITER_LANES * WRITER_STRIDE, 4, UINT32_C(0x39393939));
    end = focused_writer_fill(end, address, 4, UINT32_C(0x61616161));
    end = focused_writer_fill(end, address, 4, UINT32_C(0x74747474));
    end = focused_writer_fill(end, address + WRITER_STRIDE + 8, 4, UINT32_C(0x74747474));
    put(end, OP_END, NULL, 0);
    writer_probe.active = 1;
    writer_probe.cancel = cancel;
    uint64_t handle = (uintptr_t)stream;
    const uint64_t fence = b->submit(&handle, 1);
    CHECK(fence && b->fence_wait(fence, UINT64_C(10000000000)), "submit mixed continued and tail GPU writes");
    writer_probe.active = 0;
    free(stream);
    CHECK(writer_probe.initial_scene == fence && writer_probe.automatic_progress_point > 0 &&
           writer_probe.explicit_cut_point >= writer_probe.automatic_progress_point,
          "independent writer pressure advanced the real original scene before the explicit fixture cut");
    CHECK(writer_probe.before_tail_writers < 2048 && writer_probe.pending_before_tail == 0,
          "only retained range exclusions survive marker, active writers=%u pending=%u",
          writer_probe.before_tail_writers, writer_probe.pending_before_tail);
    const RcRegistryStats after = rc_registry_stats(rc_registry_runtime());
    CHECK(!after.fail_closed && after.writer_refusals == before.writer_refusals, "registry headroom survived authored burst");

    end = put(short_ops, OP_BEGIN, NULL, 0);
    const p_copy_b2b readback = {address, dst, bytes};
    end = put(end, OP_COPY_B2B, &readback, sizeof readback);
    CHECK(xf_submit(b, short_ops, end), "actual final Vulkan buffer readback");
    b->guest_read(address, bytes);
    unsigned written = 0, guard = 0;
    const uint8_t *twin = (const void *)(uintptr_t)address;
    const uint8_t *out = (const void *)(uintptr_t)dst;
    for (unsigned i = 0; i < bytes; ++i) {
        uint8_t expected = i % WRITER_STRIDE < 4 ? 0x39 : 0xd4;
        if (i < 4) expected = cancel ? 0x61 : 0x74;
        if (!cancel && i >= WRITER_STRIDE + 8 && i < WRITER_STRIDE + 12) expected = 0x74;
        CHECK(out[i] == expected, "final byte %u got %#x expected %#x", i, out[i], expected);
        CHECK(twin[i] == expected, "guest twin byte %u got %#x expected %#x", i, twin[i], expected);
        if (expected == 0xd4) guard++;
        else written++;
    }
    printf("writer-prefix-fixture: passed mode=%s scene=%llu automatic_point=%llu cut_point=%llu "
           "original_writes=%u last_pending=%u exclusions=%u written_bytes=%u guard_bytes=%u\n",
           cancel ? "canceled" : "continued", (unsigned long long)fence,
           (unsigned long long)writer_probe.automatic_progress_point, (unsigned long long)writer_probe.explicit_cut_point,
           WRITER_BURST + 3, writer_probe.pending_before_tail, writer_probe.before_tail_writers, written, guard);
    b->pool_fini(&device);
    b->pool_fini(&cpu);
    return 0;
}

