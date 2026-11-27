#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct PoolRec { int value; } PoolRec;
#include "snapshot_partition_extract.h"

static int equal(SnapRange a, SnapRange b) {
    return a.r == b.r && a.off == b.off && a.size == b.size && a.soff == b.soff && a.chunk == b.chunk;
}

int main(void) {
    PoolRec pools[2] = {{1}, {2}};
    const SnapWord words[] = {{pools, 0x20}, {pools, 0x24}, {pools + 1, 0x8}};
    const SnapRange original[] = {
        {pools, 0, 0x1840, 0x100, 0},
        {pools, 0x10, 0x20, 0x300, 1},
        {pools + 1, 8, 4, 0x800, 2},
        {pools + 1, 0x10, 4, 0x900, 3},
    };
    const SnapRange expected[] = {
        {pools, 0, 0x20, 0x100, 0},
        {pools, 0x28, 0x1818, 0x128, 0},
        {pools, 0x10, 0x10, 0x300, 1},
        {pools, 0x28, 8, 0x318, 1},
        {pools + 1, 0x10, 4, 0x900, 3},
    };
    const SnapWordPreimage comparison[] = {
        {0, {pools, 0x20, 4, 0x120, 0}}, {1, {pools, 0x24, 4, 0x124, 0}},
        {0, {pools, 0x20, 4, 0x310, 1}}, {1, {pools, 0x24, 4, 0x314, 1}},
        {2, {pools + 1, 8, 4, 0x800, 2}},
    };
    SnapRange ordinary[7] = {0};
    SnapWordPreimage evidence[6] = {0};
    size_t n = 999, ne = n;
    assert(!snapshot_partition(original, 4, words, 3, ordinary, 4, &n, evidence, 6, &ne));
    assert(!n && !ne && !ordinary[0].r && !evidence[0].pre.r);
    assert(!snapshot_partition(original, 4, words, 3, ordinary, 7, &n, evidence, 4, &ne));
    assert(!n && !ne && !ordinary[0].r && !evidence[0].pre.r);
    assert(snapshot_partition(original, 4, words, 3, ordinary, 7, &n, evidence, 6, &ne));
    assert(n == 5 && ne == 5);
    for (size_t i = 0; i < n; ++i) assert(equal(ordinary[i], expected[i]));
    for (size_t i = 0; i < ne; ++i) {
        assert(evidence[i].word == comparison[i].word);
        assert(equal(evidence[i].pre, comparison[i].pre));
    }
    const SnapWord duplicate[] = {{pools, 0x24}, {pools, 0x24}};
    assert(!snapshot_partition(original, 4, duplicate, 2, ordinary, 7, &n, evidence, 6, &ne));
    const SnapWord unaligned[] = {{pools, 0x21}};
    assert(!snapshot_partition(original, 4, unaligned, 1, ordinary, 7, &n, evidence, 6, &ne));
    const SnapRange bad[] = {{pools, 4, 4, UINT64_MAX - 3, 1}};
    assert(!snapshot_partition(bad, 1, words, 3, ordinary, 7, &n, evidence, 6, &ne));
    assert(snapshot_partition(original, 4, NULL, 0, ordinary, 7, &n, NULL, 0, &ne));
    assert(n == 4 && !ne);
    for (size_t i = 0; i < n; ++i) assert(equal(ordinary[i], original[i]));
    puts("actual staged SNL partition PASS (0x1840 range, overlapping preimages, adjacent holes, rollback, no marker)");
    return 0;
}
