#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

typedef struct { uint64_t lo, hi, off, dropped; } Reg;
typedef struct { uint64_t buf; } Arena;
typedef struct { uint64_t capture, addr, size, align; uint32_t region, pad; } VkUsnapLease;
typedef struct { uint64_t buffer, offset, range; } VkDescriptorBufferInfo;

static struct { uint64_t capture, hits; int on, indexed, nreg; Reg *reg; Arena *arena; } U;
static uint64_t mixed_snapshot_samples, mixed_snapshot_searches_saved;
static int route_cadence_work_capture;
static _Thread_local uint64_t cut;

static uint64_t vk_exec_epoch(int write) { (void)write; return cut; }
static int rt_knob(const char *name, const char *fallback) {
    (void)name;
    (void)fallback;
    return 1;
}

/* SELECTORS */

static uint32_t rand32(uint32_t *state) {
    *state = *state * UINT32_C(1664525) + UINT32_C(1013904223);
    return *state;
}

static Arena arena = {0x12345};
static Reg rows[400];

static void capture(int count, int clustered, uint64_t salt) {
    uint64_t offset = 0;
    for (int i = 0; i < count; ++i) {
        const uint64_t address = 0x7100000000ull + salt + (uint64_t)i * (clustered ? 768 : 8192);
        const uint64_t size = clustered ? 512 : i & 3 ? 1280 : 5632;
        rows[i] = (Reg){address, address + size, offset, 0};
        offset += size;
    }
    ++U.capture;
    U.reg = rows;
    U.nreg = count;
    U.arena = &arena;
    U.on = count != 0;
}

static void compare(uint64_t address, uint64_t bytes, uint64_t align, uint64_t worker_cut,
                    uint32_t prev_region, uint32_t member_hint) {
    VkDescriptorBufferInfo a = {0xaaaa, 7, 9}, b = a;
    VkUsnapLease first, second;
    cut = worker_cut;
    uint32_t old_hint = member_hint, new_hint = member_hint;
    snapshot_region_hint = prev_region;
    int base = baseline_find(address, bytes, align, &a, &first, &old_hint);
    const uint32_t base_last = snapshot_region_hint;
    snapshot_region_hint = prev_region;
    int trial = candidate_find(address, bytes, align, &b, &second, &new_hint);
    assert(base == trial && base_last == snapshot_region_hint && old_hint == new_hint);
    assert(!memcmp(&a, &b, sizeof a) && !memcmp(&first, &second, sizeof first));
}

static void differential(void) {
    uint32_t rng = 101;
    for (int r = 0; r < 8; ++r) {
        capture(r == 0 ? 0 : r == 1 ? 16 : r & 1 ? 220 : 362, !!(r & 2), (uint64_t)r << 16);
        snapshot_index_build();
        compare(UINT64_MAX - 3, 16, 1, 0, 0, 0);
        compare(0, 1, 0, 0, 0, 0);
        for (int i = 0; i < U.nreg; ++i) {
            rows[i].dropped = i % 3 == 1 ? 16 : i % 3 == 2 ? 24 : 0;
            for (unsigned c = 0; c < 4; ++c) {
                const uint64_t worker_cut = c == 3 ? UINT64_MAX : c * 8 + 8;
                compare(rows[i].lo, 128, 256, worker_cut, UINT32_MAX, 0);
                compare(rows[i].hi - 256, 256, 256, worker_cut, UINT32_MAX, 0);
                compare(rows[i].hi, 1, 1, worker_cut, UINT32_MAX, 0);
                compare(rows[i].lo, 0, 1, worker_cut, 0, 0);
                compare(rows[i].lo + 1, 128, 256, worker_cut, i, i + 1);
                compare(rows[i].hi - 1, 16, 1, worker_cut, i, i + 1);
                compare(rows[i].lo - 1, 1, 4, worker_cut, i, i + 1);
            }
        }
        for (int i = 0; i < U.nreg * 50; ++i) {
            const unsigned k = rand32(&rng) % U.nreg;
            const uint64_t address = rows[k].lo + ((rand32(&rng) >> 8) & 8191);
            const uint64_t bytes = (rand32(&rng) >> 12) & 511;
            compare(address, bytes, 1u << (rand32(&rng) & 9u), UINT64_MAX,
                    rand32(&rng) % U.nreg, 1 + rand32(&rng) % U.nreg);
        }
        // An earlier directory with numerically identical regions must no longer be current.
        ++U.capture;
        for (int i = 0; i < U.nreg; ++i) compare(rows[i].lo, 128, 128, 0, UINT32_MAX, 0);
    }
}

static uint64_t ticks(void) {
    LARGE_INTEGER tick;
    QueryPerformanceCounter(&tick);
    return (uint64_t)tick.QuadPart;
}

static volatile uint64_t tally;

static double measure(int trial, int nreg, int lookups, int clustered, int repeated) {
    enum { SUBMISSIONS = 1800, REQUESTS = 1800 };
    uint32_t order[REQUESTS];
    uint32_t rng = 31;
    for (int i = 0; i < lookups; ++i) {
        order[i] = repeated && i % 10 < repeated && i ? order[i - 1] : (rand32(&rng) >> 8) % nreg;
    }
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    const uint64_t begin = ticks();
    uint64_t checksum = 0;
    cut = UINT64_MAX;
    for (int n = 0; n < SUBMISSIONS; ++n) {
        capture(nreg, clustered, ((uint64_t)n & 3u) << 16);
        if (trial) snapshot_index_build();
        snapshot_region_hint = UINT32_MAX;
        for (int i = 0; i < lookups; ++i) {
            const Reg *r = &rows[order[i]];
            VkDescriptorBufferInfo output;
            VkUsnapLease lease;
            int found = trial ? candidate_find(r->lo, 128, 256, &output, &lease, NULL) :
                                baseline_find(r->lo, 128, 256, &output, &lease, NULL);
            assert(found);
            checksum += output.offset;
        }
    }
    tally += checksum;
    return (ticks() - begin) * 1e6 / (double)frequency.QuadPart / SUBMISSIONS;
}

int main(int argc, char **argv) {
    differential();
    if (argc > 1 && !strcmp(argv[1], "--check")) return 0;
    for (unsigned s = 0; s < 2; ++s) {
        const int nreg = s ? 362 : 220;
        const int lookups = s ? 1619 : 1148;
        for (int clustered = 0; clustered < 2; ++clustered) {
            for (int repeated = 0; repeated <= 8; repeated += 4) {
                double a[5], b[5];
                for (int i = 0; i < 5; ++i) {
                    if (i & 1) {
                        b[i] = measure(1, nreg, lookups, clustered, repeated);
                        a[i] = measure(0, nreg, lookups, clustered, repeated);
                    } else {
                        a[i] = measure(0, nreg, lookups, clustered, repeated);
                        b[i] = measure(1, nreg, lookups, clustered, repeated);
                    }
                }
                printf("regions=%d lookups=%d clustered=%d repeated=%d/10 us/submission old:", nreg, lookups, clustered, repeated);
                for (int i = 0; i < 5; ++i) printf(" %.3f", a[i]);
                printf(" indexed:");
                for (int i = 0; i < 5; ++i) printf(" %.3f", b[i]);
                putchar('\n');
            }
        }
    }
}
