"""Diagnostic-only cumulative counters for NEXT resource work, without verbose perf tracing."""

def apply(source: str) -> str:
    source=source.replace('\r\n','\n')
    if 'resource-observer frame=' in source:raise ValueError('Resource observer already applied')
    anchor='    sweep_pressure();\n    static uint64_t log_at;'
    assert source.count(anchor)==1, 'Review changed submission hook before applying observer'
    observer=r'''    sweep_pressure();
    // Private diagnostic observer: one cumulative snapshot per 60 present frames, with normal verbose tracing off.
    // Counters are never reset here; pending bytes and the measured deficit are instantaneous gauges.
    static uint64_t resource_observer_bucket = UINT64_MAX;
    uint64_t resource_observer_frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (resource_observer_frame / 60 != resource_observer_bucket) {
        resource_observer_bucket = resource_observer_frame / 60;
        if (rt_trace & RT_TRACE_PERF) rt_fatal("resource-observer requires verbose perf tracing off for cumulative counters");
        rt_log("resource-observer frame=%llu qpc_ns=%llu hashes=%llu hash_bytes=%llu hash_ns=%llu lookups=%llu "
               "hits=%llu copy_ns=%llu copied_bytes=%llu avoided_texels=%llu collisions=%llu "
               "reclaim_checks=%llu inspected=%llu scheduled_bytes=%llu pending_checks=%llu reclaim_ns=%llu "
               "pending_bytes=%llu commit_deficit_bytes=%llu early_hits=%llu certificate_hits=%llu snapshot_bytes=%llu "
               "snapshot_refused=%llu cow=%llu cow_bytes=%llu resident_bytes=%llu live_bytes=%llu retained_bytes=%llu "
               "partial=%llu regions_saved=%llu staging_saved=%llu same_owner_hits=%llu",
               (unsigned long long)resource_observer_frame, (unsigned long long)kern_now_ns(),
               (unsigned long long)material_stats.hashes, (unsigned long long)material_stats.hash_bytes,
               (unsigned long long)material_stats.hash_ns, (unsigned long long)material_stats.lookups,
               (unsigned long long)material_stats.hits, (unsigned long long)material_stats.copy_ns,
               (unsigned long long)material_stats.copied_bytes, (unsigned long long)material_stats.avoided_texels,
               (unsigned long long)material_stats.collisions, (unsigned long long)reclaim_stats.checks,
               (unsigned long long)reclaim_stats.inspected, (unsigned long long)reclaim_stats.scheduled,
               (unsigned long long)reclaim_stats.pending, (unsigned long long)reclaim_stats.ns,
               (unsigned long long)vk_mem_reclaim_pending(), (unsigned long long)commit_deficit,
               (unsigned long long)material_stats.early_hits, (unsigned long long)material_stats.certificate_hits,
               (unsigned long long)material_stats.snapshot_bytes, (unsigned long long)material_stats.snapshot_refused,
               (unsigned long long)material_stats.cow, (unsigned long long)material_stats.cow_bytes,
               (unsigned long long)material_ledger.resident_bytes, (unsigned long long)material_ledger.live_bytes,
               (unsigned long long)material_ledger.retained_bytes, (unsigned long long)ru_partial,
               (unsigned long long)ru_regions_saved, (unsigned long long)ru_staging_saved, (unsigned long long)material_stats.same_owner_hits);
    }
    static uint64_t log_at;'''
    return source.replace(anchor,observer,1)
