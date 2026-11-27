int mem_lazy_range_unborrowed(uint64_t address, uint64_t size, uint64_t native_buffer, uint64_t native_offset) {
    if (!size || !native_buffer || address >= RT_ADDRESS_LIMIT || size > RT_ADDRESS_LIMIT - address ||
        size > UINT64_MAX - native_offset) return 0;
    if (!__atomic_load_n(&lz_on, __ATOMIC_RELAXED)) return 1;
    if (!mem_lazy_provider_transition_try()) return 0;
    int unborrowed = 1;
    for (int i = 0; i < lz_n; ++i) {
        const LzSeg *s = &lzs[i];
        if (address < s->hi && address + size > s->lo) {
            unborrowed = 0;
            break;
        }
        if (s->h0 == native_buffer) {
            const uint64_t lo = s->lo + (uint64_t)s->delta;
            const uint64_t bytes = s->hi - s->lo;
            if (bytes > UINT64_MAX - lo || (native_offset < lo + bytes && native_offset + size > lo)) {
                unborrowed = 0;
                break;
            }
        }
    }
    mem_lazy_provider_transition_end();
    return unborrowed;
}
