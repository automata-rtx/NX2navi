// A lazy fault may wait for the recorder. Keep the exact source mapped, and acquire the
// fault exclusion only if it is immediately available. No GPU fetch is possible in this hold.
int mem_regular_read_hold(uint64_t address, uint64_t size) {
    if (!size || address >= RT_ADDRESS_LIMIT || size > RT_ADDRESS_LIMIT - address || !mem_read_hold(address, size))
        return 0;
    if (!plat_mutex_trylock(&frz_lock)) {
        mem_read_release();
        return 0;
    }
    const uint64_t end = address + size;
    int lazy = 0;
    for (uint64_t region = address >> FRZ_SHIFT; region <= ((end - 1) >> FRZ_SHIFT); region++) {
        if (prb[region]) goto outside;
        lazy |= lzr[region] != 0;
    }
    if (lazy)
        for (int i = 0; i < lz_n; i++)
            if (lzs[i].lo < end && address < lzs[i].hi) goto outside;
    return 1;

outside:
    plat_mutex_unlock(&frz_lock);
    mem_read_release();
    return 0;
}

void mem_regular_read_release(void) {
    plat_mutex_unlock(&frz_lock);
    mem_read_release();
}
