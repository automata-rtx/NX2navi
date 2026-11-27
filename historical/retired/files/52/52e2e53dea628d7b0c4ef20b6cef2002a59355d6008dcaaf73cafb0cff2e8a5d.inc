static const GfxShader *probe_adopted_cs, *probe_dormant_cs;
static const VkPipeInfo *probe_retained_info;
static unsigned probe_recorded_parts;

static Pipe *probe_compute_entry(const GfxShader *cs) {
    const struct { const GfxShader *cs; uint64_t compute; } key = {cs, 1};
    return pipe_find(&key, sizeof key, key_hash(&key, sizeof key));
}

static void probe_compute_prebuild(const GfxShader *cs) {
    const uint8_t fixture_iid[32] = {0};
    double reserved = 0;
    if (!gate_enter(0, &reserved)) rt_fatal("focused residency: optional reservation refused");
    lb_compute(cs, fixture_iid, 1);
    gate_leave(reserved);
}

void focused_compute_prebuild(const GfxShader *adopted, const GfxShader *dormant) {
    if (!adopted || !dormant || adopted == dormant || !ensure_init())
        rt_fatal("focused residency: distinct real compute shaders and device required");
    probe_adopted_cs = adopted;
    probe_dormant_cs = dormant;
    probe_compute_prebuild(adopted);
    probe_compute_prebuild(dormant);
    plat_mutex_lock(&P.lock);
    Pipe *a = probe_compute_entry(adopted), *d = probe_compute_entry(dormant);
    if (!a || !a->idle_link || !a->info.pipeline || !d || !d->idle_link || !d->info.pipeline ||
        a->used || d->used || a->compute_uses || d->compute_uses)
        rt_fatal("focused residency: both optional results should start dormant");
    probe_retained_info = &a->info;
    plat_mutex_unlock(&P.lock);
}

void focused_compute_check_part(int issued) {
    if (!probe_adopted_cs || !issued) return;
    plat_mutex_lock(&P.lock);
    Pipe *a = probe_compute_entry(probe_adopted_cs);
    const VkPipeline retained = a ? a->info.pipeline : VK_NULL_HANDLE;
    const int owned = a && a->used && a->compute_uses;
    if (owned && (!retained || a->compute_uses != 1 || a->idle_link || &a->info != probe_retained_info))
        rt_fatal("focused residency: exactly one recording owner must retain the acquired pipeline");
    plat_mutex_unlock(&P.lock);
    if (!owned) return;
    const unsigned reclaimed = idle_compute_reclaim(NULL, NULL);
    plat_mutex_lock(&P.lock);
    if (a->info.pipeline != retained || probe_compute_entry(probe_dormant_cs) ||
        (probe_recorded_parts == 0 && reclaimed != RC_BUDGET_RECLAIM_DESTROYED))
        rt_fatal("focused residency: reclaim should destroy the dormant handle and preserve the recording handle");
    ++probe_recorded_parts;
    plat_mutex_unlock(&P.lock);
}

void focused_compute_check_retired(unsigned phase) {
    plat_mutex_lock(&P.lock);
    Pipe *a = probe_compute_entry(probe_adopted_cs);
    if (!a || a->compute_uses || !a->info.pipeline || !a->idle_link || probe_recorded_parts != phase + 1)
        rt_fatal("focused residency: safe completion did not return the recording lease");
    plat_mutex_unlock(&P.lock);
    if (idle_compute_reclaim(NULL, NULL) != RC_BUDGET_RECLAIM_DESTROYED)
        rt_fatal("focused residency: reclaim should destroy the retired Vulkan handle");
    plat_mutex_lock(&P.lock);
    a = probe_compute_entry(probe_adopted_cs);
    if (!a || &a->info != probe_retained_info || a->info.pipeline || !a->compute_evicted)
        rt_fatal("focused residency: descriptor metadata must survive native handle eviction");
    plat_mutex_unlock(&P.lock);
    if (phase) rt_log("focused compute residency: dormant=1 recording=2 retired=2 stable_metadata=1 exact_words=64");
}
