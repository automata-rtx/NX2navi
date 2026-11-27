#pragma once

#include <stdint.h>

#define VK_RECORD_COST_BINS 16u

typedef struct {
    uint64_t bin[VK_RECORD_COST_BINS];
} VkRecordCost;

// Spread a measured recording interval over its logical draw range. Using draw counts in scaled units keeps
// bin edges exact, including runs whose draw count is not a multiple of the profile resolution.
static inline void vk_record_cost_add(VkRecordCost *cost, uint32_t draws, uint32_t first,
                                      uint32_t last, uint64_t elapsed_ns) {
    if (!draws || first >= last || last > draws || !elapsed_ns) return;
    const uint64_t a = (uint64_t)first * VK_RECORD_COST_BINS, b = (uint64_t)last * VK_RECORD_COST_BINS;
    // An OS suspension is not a representative recording cost and should only have a bounded effect.
    if (elapsed_ns > UINT64_C(100000000)) elapsed_ns = UINT64_C(100000000);
    for (unsigned i = 0; i < VK_RECORD_COST_BINS; ++i) {
        const uint64_t l = (uint64_t)i * draws, r = l + draws;
        const uint64_t lo = a > l ? a : l, hi = b < r ? b : r;
        if (hi > lo) cost->bin[i] += elapsed_ns * (hi - lo) / (b - a);
    }
}

static inline void vk_record_cost_update(VkRecordCost *prior, const VkRecordCost *sample) {
    uint64_t sum = 0;
    for (unsigned i = 0; i < VK_RECORD_COST_BINS; ++i) sum += prior->bin[i];
    for (unsigned i = 0; i < VK_RECORD_COST_BINS; ++i)
        prior->bin[i] = sum ? (3 * prior->bin[i] + sample->bin[i]) / 4 : sample->bin[i];
}

static inline void vk_record_cost_targets(const VkRecordCost *cost, uint32_t draws, unsigned n,
                                          uint32_t min_draws, uint32_t *cuts) {
    if (n < 2 || draws / n < min_draws) return;
    uint64_t total = 0;
    for (unsigned i = 0; i < VK_RECORD_COST_BINS; ++i) total += cost->bin[i];
    unsigned i = 0;
    uint64_t done = 0;
    uint32_t first = 0;
    for (unsigned j = 1; j < n; ++j) {
        uint32_t at = (uint64_t)draws * j / n;
        if (total) {
            const uint64_t want = total * j / n;
            while (i + 1 < VK_RECORD_COST_BINS && done + cost->bin[i] <= want) done += cost->bin[i++];
            if (cost->bin[i]) {
                const uint64_t start = (uint64_t)i * draws;
                const uint64_t fraction = (want - done) * draws / cost->bin[i];
                at = (start + fraction + VK_RECORD_COST_BINS / 2) / VK_RECORD_COST_BINS;
            }
        }
        const uint32_t lo = first + min_draws, hi = draws - (n - j) * min_draws;
        at = at < lo ? lo : at > hi ? hi : at;
        cuts[j - 1] = first = at;
    }
}
