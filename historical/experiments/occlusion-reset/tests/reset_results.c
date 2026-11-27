#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

enum { OQ_N = 512, VK_SUCCESS = 0, VK_NOT_READY = 1,
       VK_QUERY_RESULT_64_BIT = 1, VK_QUERY_RESULT_WITH_AVAILABILITY_BIT = 2, RT_TRACE_PERF = 1 };
typedef int VkDevice, VkResult;
typedef struct { uint64_t address, bytes, mapping; } CpuResultTarget;
typedef struct {
    uint64_t addr, seq;
    CpuResultTarget target;
    uint64_t result_value;
    int reset, resolved;
    volatile int32_t lost;
    uint32_t n, cap, first, *q;
    void *release_block;
} OqSegment;

static int oq_pool = 7;
static uint64_t oq_count;
static uint32_t oq_next;
static volatile uint8_t oq_busy[OQ_N];
static uint64_t query_values[OQ_N], published[16];
static unsigned char available[OQ_N];
static unsigned read_calls, reset_calls, device_polls, completed, canceled, num_published;
static int fail_early, rt_trace;
static uint64_t late_counts;
static struct { VkDevice device; } ctx = {1};

#define LOG_ONCE(...) ((void)0)
static typeof(ctx) *vk_ctx(void) { return &ctx; }
static void vk_device_lost_check(VkResult result, const char *what) { (void)what; assert(result == VK_SUCCESS); }
static void vk_device_lost_poll(void) { ++device_polls; }
static void rt_fatal(const char *format, ...) { (void)format; abort(); }
static void rt_log(const char *format, ...) { (void)format; }
static int cfg_bool(const char *name) { assert(!strcmp(name, "NX2NAVI_OQ_BATCH")); return 1; }
#if CANDIDATE
static struct { uint64_t frames; } gfx_counters = {60};
static int rt_knob(const char *name, const char *fallback) {
    assert(!strcmp(name, "OQ_RESET_TRACE") && !strcmp(fallback, "0"));
    return 1;
}
#endif

static void vkResetQueryPool(VkDevice dev, int pool, uint32_t first, uint32_t count) {
    assert(dev == ctx.device && pool == oq_pool && first < OQ_N && count <= OQ_N - first && count <= 256);
    ++reset_calls;
    for (uint32_t q = first; q < first + count; ++q) {
        assert(oq_busy[q]);
        available[q] = 0;
        query_values[q] = 0;
    }
}

static VkResult vkGetQueryPoolResults(VkDevice dev, int pool, uint32_t first, uint32_t count,
                                     size_t bytes, uint64_t *data, size_t stride, unsigned flags) {
    assert(dev == ctx.device && pool == oq_pool && count > 0 && count <= OQ_N - first);
    assert(bytes == (size_t)count * 16 && stride == 16);
    assert(flags == (VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT));
    ++read_calls;
    VkResult status = VK_SUCCESS;
    for (uint32_t i = 0; i < count; ++i) {
        data[2 * i] = query_values[first + i];
        data[2 * i + 1] = available[first + i];
        if (!available[first + i]) status = VK_NOT_READY;
    }
    return status;
}

static int mem_cpu_result_write_hold(uint64_t address, uint64_t bytes, uint64_t mapping, int early) {
    assert(address == 0x8000 && bytes == 16 && mapping == 42);
    return !(fail_early && early);
}
static int vk_sync_effect_late(void) { return 0; }
static void write_counter(uint64_t addr, uint64_t value) {
    assert(addr == 0x8000 && num_published < 16);
    published[num_published++] = value;
}
static void pending_finished(uint64_t addr, uint64_t seq, int wrote) {
    assert(addr == 0x8000 && seq);
    if (wrote) ++completed;
    else ++canceled;
}
static void result_target_dispose(CpuResultTarget *target, int wrote, int early) {
    assert(target->bytes == 16);
    assert(!wrote || !early);
}
/* OQ_RUNTIME */

static void begin_slot(uint32_t q, uint64_t value, int ready) {
    assert(q < OQ_N && !oq_busy[q] && !available[q]);
    oq_busy[q] = 1;
    available[q] = (unsigned char)ready;
    query_values[q] = value;
}

static void settle(int reset, const uint32_t *slots, uint32_t count, int lost, int defer) {
    OqSegment s = {.n = count, .q = &s.first, .reset = reset, .lost = lost};
    if (!reset) {
        s.addr = 0x8000;
        s.seq = 1;
        s.target = (CpuResultTarget){s.addr, 16, 42};
    }
    if (count == 1) s.first = slots[0];
    if (count > 1) {
        s.q = malloc((size_t)count * sizeof *s.q);
        assert(s.q);
        memcpy(s.q, slots, (size_t)count * sizeof *s.q);
    }
    if (defer) {
        fail_early = 1;
        assert(!oq_prefix(&s) && s.resolved);
        unsigned reads = read_calls;
        unsigned resets = reset_calls;
        oq_cb(&s);
        assert(reads == read_calls && resets == reset_calls);
        fail_early = 0;
    } else {
        oq_cb(&s);
    }
}

int main(void) {
    begin_slot(10, 7, 1);
    begin_slot(11, 8, 1);
    begin_slot(12, 9, 1);
    begin_slot(13, 19, 1);
    oq_next = 14;
    settle(0, (uint32_t[]){10}, 1, 0, 1);
    settle(1, (uint32_t[]){12, 11}, 2, 0, 0);
    settle(0, (uint32_t[]){13}, 1, 0, 0);

    // A later recording reuses a discarded slot after the host reset.
    oq_reset_flush(ctx.device);
    begin_slot(11, 300, 1);
    settle(0, (uint32_t[]){11}, 1, 0, 0);
    settle(1, NULL, 0, 0, 0);

    // Cold reset-only slots cross a batch boundary and require no numeric result.
    uint32_t bulk[300];
    for (uint32_t n = 0; n < 300; ++n) {
        bulk[299 - n] = 50 + n;
        begin_slot(50 + n, 50 + n, 1);
    }
    oq_next = 350;
    const unsigned reads_before_reset = read_calls;
    settle(1, bulk, 300, 0, 0);
    const unsigned cold_reads = read_calls - reads_before_reset;
    oq_reset_flush(ctx.device);
    for (uint32_t n = 0; n < 300; ++n) assert(!oq_busy[50 + n] && !available[50 + n]);

    // Cancellation of an unsubmitted reset cannot make earlier handed query slots reusable.
    begin_slot(360, 27, 1);
    begin_slot(361, 99, 0);
    oq_next = 362;
    OqSegment abandoned = {.reset = 1, .n = 1, .first = 360, .q = &abandoned.first};
    oq_cancel(&abandoned, 0);
    assert(oq_busy[360] && available[360]);
    settle(0, (uint32_t[]){361, 360}, 2, 0, 0);
    assert(device_polls == 1);
    settle(1, NULL, 0, 0, 0);
    settle(0, NULL, 0, 1, 0);
    oq_reset_flush(ctx.device);
    for (uint32_t i = 0; i < OQ_N; ++i) assert(!oq_busy[i]);
    assert(num_published == 5 && completed == 5 && canceled == 0);
    assert(published[0] == 7 && published[1] == 19 && published[2] == 319 && published[3] == 28 && published[4] == 1);
#if CANDIDATE
    assert(oq_reset_probe.discarded_segments == 2 && oq_reset_probe.discarded_slots == 302);
    assert(oq_reset_probe.result_segments == 4 && oq_reset_probe.result_slots == 5);
#endif
    printf("%llu,%llu,%llu,%llu,%llu; published=%u\n%u\n%u\n",
        (unsigned long long)published[0], (unsigned long long)published[1], (unsigned long long)published[2],
        (unsigned long long)published[3], (unsigned long long)published[4], completed, cold_reads, read_calls);
    oq_batch_drop();
    return 0;
}
