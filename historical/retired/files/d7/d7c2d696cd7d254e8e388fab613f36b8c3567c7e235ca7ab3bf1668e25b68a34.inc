static void complete_graphics_prefix(uint64_t scene, uint64_t epoch, uint64_t point) {
    if (!vk_completion_graphics_writes_pending()) return;
    uint32_t count = 0;
    uint64_t writers = 0;
    plat_mutex_lock(&st_lock);
    // This scene still has an open recording tail. Its final scene callbacks cannot run concurrently.
    // A retained part query reads only published fate and never takes a renderer lock.
    Pending *ready = malloc((size_t)qn * sizeof *ready);
    if (ready) {
        int retained = qhead;
        for (int i = qhead; i < qhead + qn; ++i) {
            Pending pending = queue[i];
            if (pending.fence == scene && pending.prefix_ready &&
                pending.prefix_ready(pending.arg, epoch, point)) {
                ready[count++] = pending;
                writers += pending.prefix_writers;
                graphics_owned_removed(pending);
            } else {
                queue[retained++] = pending;
            }
        }
        qn = retained - qhead;
        if (!qn) qhead = 0;
    }
    plat_mutex_unlock(&st_lock);
    // Settlement invalidates source receipts and can call resource adapters. Never run it under st_lock.
    for (uint32_t i = 0; i < count; ++i) ready[i].fn(ready[i].arg);
    free(ready);
    static uint32_t reports;
    if (count && reports < 32 && rt_knob("WRITER_PREFIX_TRACE", "0")) {
        reports++;
        rt_log("resource-core writer-prefix retired scene=%llu epoch=%llu point=%llu owners=%u writers=%llu pending=%llu",
               (unsigned long long)scene, (unsigned long long)epoch, (unsigned long long)point,
               count, (unsigned long long)writers, (unsigned long long)vk_completion_graphics_writes_pending());
    }
}
