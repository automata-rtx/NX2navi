#include "named_pool_worker_reuse_key.h"

/* Protected by the named planner and the pool/texture locks used by the ordinary path. */
static NamedPoolReuseKey named_pool_seal;

static int named_pool_reuse_enabled(void) {
    static int mode = -1;
    if (mode < 0) mode = rt_knob("NAMED_POOL_WORKER_REUSE", "0") != 0;
    return mode;
}

static NamedPoolReuseEpoch named_pool_live_sources(void) {
    return (NamedPoolReuseEpoch){
        .mapping = mem_mapping_serial(), .protection = mem_protection_serial(), .bytes = vk_mem_dependency_serial(),
        .topology = vk_native_effect_topology(), .images = vk_texture_table_source_serial_locked()
    };
}

static NamedPoolReuseEpoch named_pool_live_epoch(void) {
    NamedPoolReuseEpoch epoch = named_pool_live_sources();
    RcRegistryJournalWindow journal;
    rc_registry_journal_window_begin(rc_registry_runtime(), 0, 0, 0, &journal);
    epoch.authority = journal.authority;
    epoch.content = journal.content_end;
    epoch.schedule = journal.schedule_end;
    return epoch;
}

static void named_pool_unexpected_region(uint32_t first, uint32_t last, void *context) {
    (void)first;
    (void)last;
    (void)context;
}

/* Check the actual watch cursors as well as producer epochs. No notification is consumed by this probe. */
static int named_pool_watch_current(NamedPoolReuseEpoch epoch) {
    const TextureTableWatch *watch = &named_table.watch;
    if (!watch->ranges || !watch->exact || named_table.dirty_words || fresh_deps_dirty_count(watch->ranges) ||
        watch->images == UINT64_MAX || watch->images != epoch.images ||
        watch->content != epoch.content || watch->schedule != epoch.schedule ||
        watch->byte_serial != epoch.bytes || !vk_native_effect_topology_current(epoch.topology)) return 0;
    uint64_t mapping = watch->mapping, protection = watch->protection, gpu = watch->gpu_mapping;
    return mem_mapping_events(&mapping, named_pool_unexpected_region, NULL) && mapping == watch->mapping &&
           mem_protection_events(&protection, named_pool_unexpected_region, NULL) && protection == watch->protection &&
           vk_texture_table_gpu_mapping_events(&gpu, named_pool_unexpected_region, NULL) && gpu == watch->gpu_mapping &&
           named_pool_epoch_equal(epoch, named_pool_live_epoch());
}

static void named_pool_note_write(RcSourceRange range, void *state) {
    if (!*(int *)state && (!rc_range_valid(range) || range.backing != RC_GUEST_COMPATIBILITY_BACKING ||
        fresh_deps_any_overlap(named_table.watch.ranges, range.offset, range.size)))
        *(int *)state = 1;
}

static int named_pool_reuse_scope(const VkExec *ex, const VkPipeInfo *info) {
    const DrawCtx *draw = ex->dc;
    const VkPipeInfo *indirect = draw->indirect_pipe_info;
    if (!indirect || !(indirect->pool & VK_PIPE_POOL_INDIRECT) ||
        info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS ||
        ((uint32_t)info->pool & ((1u << VK_POOL_KINDS) - 1u)) != INDIRECT_IMAGE_KINDS ||
        draw->table_retry || draw->table_prefix != TABLE_PREFIX_IDLE || draw->table_prefix_cut ||
        draw->table_retry_sampler.authored || draw->table_retry_sampler.compatibility ||
        draw->flat3d_pool_ready || rc_registry_position_valid(draw->indirect_spare_at) || ex->nfbl ||
        vk_exec_shared() || table_reuse_census_on()) return 0;
    return 1;
}

static int named_pool_writes_disjoint(void) {
    if (!named_table.watch.ranges || !named_table.watch.exact) return 0;
    int writes = 0;
    return named_table_visit_write_ranges(named_pool_note_write, &writes) && !writes;
}

static int named_pool_retries_due(uint64_t frame, uint64_t deadline) {
    return named_table.retries && (named_table.sampled_retry_frame != frame ||
           (named_table.backlog && (!deadline || kern_now_ns() < deadline)));
}

static NamedPoolReuseKey named_pool_live_key(const VkExec *ex, const SamplerSelection *samplers) {
    const uint32_t root = indirect_pool.current;
    if (!root || !samplers->authored || !named_table.installed || !named_table.cut) return (NamedPoolReuseKey){0};
    const IndirectRoot *r = &indirect_pool.root[root - 1];
    const RcRegistryPosition position = vk_exec_resource_position();
    if (!rc_registry_position_open(rc_registry_runtime(), position) || r->cut != named_table.cut ||
        !vk_texture_table_cut_current_locked(named_table.cut) || !indirect_history_complete(r) ||
        r->image_cursor != PL.logn || r->kinds != INDIRECT_IMAGE_KINDS ||
        named_table.kinds != r->kinds || named_table.epoch != vk_texture_epoch() ||
        named_table.position.scene != position.scene || named_table.position.ordinal > position.ordinal ||
        r->lease.pool_id != samplers->authored->incarnation || r->lease.version != samplers->authored->revision ||
        r->lease.policy != samplers->policy.revision || r->lease.policy != vk_sampler_publication_policy_locked().revision ||
        vk_texture_table_cut_pool(r->cut) != nvn_texture_pool_publication_identity(ex->tex_pool).incarnation)
        return (NamedPoolReuseKey){0};
    const TextureTableFrontier *frontier = &named_table.frontier;
    const RcRegistryPosition next = frontier->heap.count ?
        texture_table_frontier_deadline(frontier, frontier->heap.ids[0]) : (RcRegistryPosition){0};
    if (next.scene && rc_registry_position_compare(next, position) <= 0) return (NamedPoolReuseKey){0};
    return (NamedPoolReuseKey){
        .epoch = named_pool_live_epoch(), .fence = ex->fence,
        .scene = position.scene, .ordinal = position.ordinal, .next_scene = next.scene, .next_ordinal = next.ordinal,
        .projection = named_table.projection_epoch, .observation = named_table.observation,
        .pool = vk_texture_table_cut_pool(r->cut),
        .authored = vk_texture_table_cut_publication(r->cut), .generation = r->lease.generation,
        .image_cursor = r->image_cursor, .image_lineage = r->image_lineage, .sampler_pool = r->lease.pool_id,
        .sampler_version = r->lease.version, .sampler_policy = r->lease.policy, .root = root,
        .kinds = r->kinds, .texture_epoch = named_table.epoch
    };
}

static VkDescriptorSet named_pool_emit_indirect(VkExec *ex, uint32_t root, SamplerSelection *wanted,
                                               uint64_t indirect_writes) {
    DrawCtx *draw = ex->dc;
    const VkPipeInfo *indirect = draw->indirect_pipe_info;
    pipeline_recording_use(ex, draw->indirect_pipe_use);
    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_GRAPHICS, draw->indirect_pipeline);
    indirect_bind(ex, indirect, root);
    if (route_cadence_on) {
        route_cadence_add(CAD_INDIRECT_ADMITTED, 1);
        route_cadence_add(CAD_INDIRECT_DRIVER_WRITES, indirect_pool.writes - indirect_writes);
    }
    indirect_report(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
    draw->indirect_issue_at = vk_exec_resource_position();
    draw->table_issue = (TextureTableIssued){0};
    draw->sampler_issue = (SamplerIssued){0};
    nvn_sampler_authored_release(wanted->authored);
    sampler_compatibility_release(wanted->compatibility);
    plat_mutex_unlock(&pool_mt);
    plat_mutex_unlock(&named_table_planning);
    return indirect_pool.set[0];
}

enum NamedPoolReuseEvent {
    NAMED_REUSE_SCOPE_MISS, NAMED_REUSE_MISS, NAMED_REUSE_HIT, NAMED_REUSE_SEALED,
    NAMED_REUSE_RECONCILED, NAMED_REUSE_CAPTURE, NAMED_REUSE_MINT_MISS, NAMED_REUSE_EVENT_COUNT
};

static void named_pool_reuse_report(enum NamedPoolReuseEvent event, uint64_t started) {
    static uint64_t counts[NAMED_REUSE_EVENT_COUNT], ns[NAMED_REUSE_EVENT_COUNT], last;
    counts[event]++;
    if (started) ns[event] += kern_now_ns() - started;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame / 60 == last) return;
    last = frame / 60;
    rt_log("named-pool reuse frame=%llu out_of_scope=%llu miss=%llu hit=%llu sealed=%llu reconciled=%llu "
           "capture=%llu mint_miss=%llu scope_ns=%llu miss_ns=%llu hit_ns=%llu capture_ns=%llu mint_ns=%llu",
           (unsigned long long)frame, (unsigned long long)counts[NAMED_REUSE_SCOPE_MISS],
           (unsigned long long)counts[NAMED_REUSE_MISS], (unsigned long long)counts[NAMED_REUSE_HIT],
           (unsigned long long)counts[NAMED_REUSE_SEALED], (unsigned long long)counts[NAMED_REUSE_RECONCILED],
           (unsigned long long)counts[NAMED_REUSE_CAPTURE], (unsigned long long)counts[NAMED_REUSE_MINT_MISS],
           (unsigned long long)ns[NAMED_REUSE_SCOPE_MISS], (unsigned long long)ns[NAMED_REUSE_MISS],
           (unsigned long long)ns[NAMED_REUSE_HIT], (unsigned long long)ns[NAMED_REUSE_CAPTURE],
           (unsigned long long)(ns[NAMED_REUSE_SEALED] + ns[NAMED_REUSE_MINT_MISS]));
}

static VkDescriptorSet named_pool_reuse_try(VkExec *ex, const VkPipeInfo *info, uint64_t started) {
    if (!named_pool_seal.root || named_pool_seal.fence != ex->fence ||
        named_pool_seal.observation != named_table.observation) {
        named_pool_reuse_report(NAMED_REUSE_MISS, started);
        return VK_NULL_HANDLE;
    }
    /* Check cheap source versions before polling retirement or taking a sampler snapshot. */
    vk_texture_lock();
    const int plausible = named_pool_sources_equal(named_pool_seal.epoch, named_pool_live_sources());
    vk_texture_unlock();
    if (!plausible) {
        named_pool_reuse_report(NAMED_REUSE_MISS, started);
        return VK_NULL_HANDLE;
    }

    TextureTableRefresh window = {0};
    named_table_open_window(&window);
    plat_mutex_lock(&pool_mt);
    SamplerSelection wanted = sampler_publication_capture(ex, info->bind_point);
    vk_texture_lock();
    NamedPoolReuseKey live = named_pool_live_key(ex, &wanted);
    int ready = !named_table.dirty_words && !named_pool_retries_due(window.frame, window.creation_deadline) &&
        !PL.wanted_reconcile && named_pool_key_matches(&named_pool_seal, &live) &&
        named_pool_writes_disjoint();
    int reconciled = 0;
    if (ready && !named_pool_epoch_equal(named_pool_seal.epoch, live.epoch)) {
        // The old source clocks and root still match. Let the same exact watcher
        // consume new registry events before accepting any forward use of its views.
        named_table_watch_refresh((RcRegistryPosition){live.scene, live.ordinal}, 1);
        const uint64_t observation = live.observation;
        live = named_pool_live_key(ex, &wanted);
        NamedPoolReuseKey checked = live;
        checked.observation = observation;
        ready = live.observation == observation + 1 && live.observation != UINT64_MAX &&
            named_pool_key_matches(&named_pool_seal, &checked);
        reconciled = ready;
    }
    ready = ready && named_pool_watch_current(live.epoch);
    if (ready) {
        named_pool_seal = live;
        named_table.position = (RcRegistryPosition){live.scene, live.ordinal};
        pool_note_load(named_table.backlog, PL.frame);
        __atomic_store_n(&pool_ready_generation, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&pool_ready_authority, 0, __ATOMIC_RELEASE);
    }
    vk_texture_unlock();
    if (ready) {
        named_marks_collect();
        vk_texture_lock();
        indirect_pool_collect_locked();
        vk_texture_unlock();
        if (reconciled) named_pool_reuse_report(NAMED_REUSE_RECONCILED, 0);
        named_pool_reuse_report(NAMED_REUSE_HIT, started);
        return named_pool_emit_indirect(ex, live.root, &wanted, indirect_pool.writes);
    }
    nvn_sampler_authored_release(wanted.authored);
    sampler_compatibility_release(wanted.compatibility);
    plat_mutex_unlock(&pool_mt);
    named_pool_reuse_report(NAMED_REUSE_MISS, started);
    return VK_NULL_HANDLE;
}

static NamedPoolReuseEpoch named_pool_reuse_before(void) {
    const uint64_t started = route_cadence_on ? kern_now_ns() : 0;
    vk_texture_lock();
    const NamedPoolReuseEpoch epoch = named_pool_live_epoch();
    vk_texture_unlock();
    named_pool_reuse_report(NAMED_REUSE_CAPTURE, started);
    return epoch;
}

static void named_pool_reuse_mint(VkExec *ex, uint32_t root, const TextureTableRefresh *refresh,
                                 const SamplerSelection *wanted, NamedPoolReuseEpoch before) {
    if (!before.authority || refresh->full || refresh->replay || refresh->prefix_delta ||
        refresh->changed || root != indirect_pool.current) return;
    const uint64_t started = route_cadence_on ? kern_now_ns() : 0;
    vk_texture_lock();
    const NamedPoolReuseKey live = named_pool_live_key(ex, wanted);
    if (live.root && named_pool_epoch_equal(before, live.epoch) && named_pool_watch_current(live.epoch) &&
        named_pool_writes_disjoint()) named_pool_seal = live;
    vk_texture_unlock();
    named_pool_reuse_report(named_pool_seal.root ? NAMED_REUSE_SEALED : NAMED_REUSE_MINT_MISS, started);
}
