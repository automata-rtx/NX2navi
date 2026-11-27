#include <windows.h>

static uint64_t visitor_elapsed(int grouped) {
    enum { WINDOWS = 4096 };
    setup_virtual();
    if (!grouped) {
        for (unsigned i = 1; i <= GROUP_ROWS; ++i) named_address_detach(i);
        named_table.watch.address_grouped = NULL;
    }
    route_cadence_on = 0;
    LARGE_INTEGER start, end, frequency;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    for (unsigned i = 0; i < WINDOWS; ++i) {
        ++submit_epoch;
        ++entry.t.serial;
        ++topology_now;  // A concurrent source outside the original mapping changed first.
        named_table.watch.group_topology = topology_now;
        texture_table_watch_address(gpu_address, &named_table.watch);
    }
    QueryPerformanceCounter(&end);
    assert(!fresh_deps_dirty_count(named_table.watch.ranges));
    for (unsigned i = 1; i <= GROUP_ROWS; ++i) assert(named_table_effective_selection(i).serial == entry.t.serial);
    route_cadence_on = 1;
    teardown();
    return (uint64_t)(end.QuadPart - start.QuadPart) * UINT64_C(1000000000) / (uint64_t)frequency.QuadPart / WINDOWS;
}

static int compare_time(const void *a, const void *b) {
    uint64_t first = *(const uint64_t *)a, second = *(const uint64_t *)b;
    return (first > second) - (first < second);
}

static void visitor_cost(void) {
    uint64_t plain[7], group[7];
    for (unsigned i = 0; i < 7; ++i) {
        if (i % 2) group[i] = visitor_elapsed(1), plain[i] = visitor_elapsed(0);
        else plain[i] = visitor_elapsed(0), group[i] = visitor_elapsed(1);
    }
    qsort(plain, 7, sizeof *plain, compare_time);
    qsort(group, 7, sizeof *group, compare_time);
    printf("virtual group (%u rows), median ns/visit: plain %llu; grouped %llu\n", GROUP_ROWS,
           (unsigned long long)plain[3], (unsigned long long)group[3]);
}
