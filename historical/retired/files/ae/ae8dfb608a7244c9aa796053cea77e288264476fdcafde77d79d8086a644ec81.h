typedef struct { PoolRec *r; uint64_t off, size, soff; int chunk; } SnapRange;
// A marked word is omitted from the ordinary tail and retains every original snapshot predicate.
typedef struct { PoolRec *r; uint64_t off; } SnapWord;
typedef struct { size_t word; SnapRange pre; } SnapWordPreimage;

static int snapshot_partition(const SnapRange *ranges, size_t count, const SnapWord *words, size_t nwords,
                              SnapRange *ordinary, size_t capacity, size_t *ordinary_count,
                              SnapWordPreimage *preimages, size_t pre_capacity, size_t *preimage_count) {
    *ordinary_count = *preimage_count = 0;
    for (size_t i = 0; i < nwords; ++i) {
        const SnapWord w = words[i];
        if (!w.r || (w.off & 3) || w.off > UINT64_MAX - 4) return 0;
        if (i && ((uintptr_t)w.r < (uintptr_t)words[i - 1].r ||
            (w.r == words[i - 1].r && w.off <= words[i - 1].off))) return 0;
    }
    for (int emit = 0; emit < 2; ++emit) {
        size_t np = 0, no = 0;
        for (size_t i = 0; i < count; ++i) {
            const SnapRange r = ranges[i];
            if (!r.r || !r.size || ((r.off | r.size | r.soff) & 3) ||
                r.size > UINT64_MAX - r.off || r.size > UINT64_MAX - r.soff || r.chunk < 0) return 0;
            uint64_t start = r.off, end = r.off + r.size;
            for (size_t j = 0; j < nwords; ++j) {
                const SnapWord w = words[j];
                if (w.r != r.r || w.off < r.off || w.off >= end) continue;
                if (no == SIZE_MAX || np == SIZE_MAX) return 0;
                if (start < w.off) {
                    if (emit) ordinary[no] = (SnapRange){r.r, start, w.off - start, r.soff + (start - r.off), r.chunk};
                    ++no;
                }
                if (emit) preimages[np] = (SnapWordPreimage){j, {r.r, w.off, 4, r.soff + (w.off - r.off), r.chunk}};
                ++np;
                start = w.off + 4;
            }
            if (start < end) {
                if (no == SIZE_MAX) return 0;
                if (emit) ordinary[no] = (SnapRange){r.r, start, end - start, r.soff + (start - r.off), r.chunk};
                ++no;
            }
        }
        if (no > capacity || np > pre_capacity || (no && !ordinary) || (np && !preimages)) return 0;
        *ordinary_count = no;
        *preimage_count = np;
    }
    return 1;
}
