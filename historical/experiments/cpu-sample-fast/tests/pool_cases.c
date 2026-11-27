typedef const PoolRec *(*PoolFn)(const VkMemSpan *, uint64_t, uint64_t);

static void probe(const PoolRec *expected, VkMemSpan span, uint64_t addr, uint64_t size) {
    assert(old_cpu_import_pool_locked(&span, addr, size) == expected);
    assert(cpu_import_pool_locked(&span, addr, size) == expected);
}

static double bench(PoolFn fn, const VkMemSpan *inputs, const uint64_t *addrs, unsigned count) {
    volatile PoolFn call = fn;
    uint64_t sum = 0;
    const clock_t began = clock();
    for (unsigned i = 0; i < 8000000; ++i) {
        unsigned k = i % count;
        const PoolRec *r = call(&inputs[k], addrs[k], 16);
        if (r) sum += r->buf;
    }
    assert(sum);
    return (double)(clock() - began) * 1000.0 / CLOCKS_PER_SEC;
}

int main(void) {
    PoolRec a, b, c, d;
    install(&a, 0x20000, 0x20100, 21, POOL_IMPORT);
    select_cache(0x20040, 16);
    VkMemSpan raw = {&a, 21, 64}, shifted = {&a, 21, 63};
    probe(&a, raw, 0x20040, 16);
    probe(NULL, raw, 0x20040, 0x100);
    probe(&a, raw, 0x20040, 0);
    probe(NULL, shifted, 0x20040, 16);
    probe(NULL, raw, UINT64_MAX - 7, 16);
    a.smap = 1;
    probe(NULL, raw, 0x20040, 16);
    a.smap = 0;
    install(&b, 0x20020, 0x200f0, 22, POOL_IMPORT);
    probe(NULL, raw, 0x20040, 16);
    probe(&b, (VkMemSpan){&b, 22, 32}, 0x20040, 16);
    assert(pidx_remove(&pool_index, &b, NULL));
    ++pool_gen;
    probe(&a, raw, 0x20040, 16);
    select_cache(0x20040, 16);
    install(&c, 0x20030, 0x20090, 23, POOL_PHYS);
    probe(NULL, raw, 0x20040, 16);
    probe(NULL, (VkMemSpan){&c, 23, 16}, 0x20040, 16);
    install(&d, 0x18000, 0x19000, 24, POOL_VIRT);
    probe(NULL, (VkMemSpan){&d, 24, 16}, 0x18010, 16);

    enum { COUNT = 3200, QUERIES = 48 };
    static PoolRec all[COUNT];
    uint64_t addresses[QUERIES];
    VkMemSpan spans[QUERIES];
    for (unsigned i = 0; i < COUNT; ++i)
        install(&all[i], 0x1000000 + i * 8192, 0x1001000 + i * 8192, i + 31, POOL_IMPORT);
    for (unsigned i = 0; i < QUERIES; ++i) {
        PoolRec *p = &all[i * 61];
        addresses[i] = p->import_lo + 16;
        spans[i] = (VkMemSpan){p, p->buf, 16};
        select_cache(addresses[i], 16);
    }
    unsigned resident = 0;
    for (unsigned i = 0; i < QUERIES; ++i) {
        resident += rhit_slot(addresses[i])->pool == spans[i].pool;
        probe(spans[i].pool, spans[i], addresses[i], 16);
    }
    printf("resident %u/%u\n", resident, QUERIES);
    for (int i = 0; i < 5; ++i) {
        double a_ms, b_ms;
        if (i & 1) {
            b_ms = bench(cpu_import_pool_locked, spans, addresses, QUERIES);
            a_ms = bench(old_cpu_import_pool_locked, spans, addresses, QUERIES);
        } else {
            a_ms = bench(old_cpu_import_pool_locked, spans, addresses, QUERIES);
            b_ms = bench(cpu_import_pool_locked, spans, addresses, QUERIES);
        }
        printf("pool %.3f %.3f\n", a_ms, b_ms);
    }
    free(pool_index.e);
    free(pool_index.maxhi);
    return 0;
}
