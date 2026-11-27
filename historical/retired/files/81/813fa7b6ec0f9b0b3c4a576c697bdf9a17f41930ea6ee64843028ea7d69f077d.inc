static int sampler_sets_available(int limit) {
    int available = 0;
    for (int i = 0; i < limit; ++i) {
        if (i + 1 == pool_indirect_spare) continue;
        available += i >= PL.nsets || !PL.sets[i] ||
            !__atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE);
    }
    return available;
}

