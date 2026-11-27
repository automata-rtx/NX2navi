#define TEST_OMITTED_KINDS 1
static int named_table_delta_trace_on(void) {
    static int mode;
    if (!mode) mode = rt_knob("TEXTURE_TABLE_DELTA_TRACE", "0") ? 2 : 1;
    return mode == 2;
}

typedef struct {
    uint64_t next_frame, full, default_checks, final_checks, unchanged_native, changed_native, owner_changes;
    uint64_t table_writes, driver_writes, whole_rewrites, resolve_ns, install_ns;
    uint64_t prefix_all, prefix_partial, prefix_miss, prefix_views, prefix_capture_ns;
    uint64_t prefix_samples, prefix_sample_ns, resolve_sample_ns, default_kind_checks_skipped, native_hold_calls;
} NamedTableDeltaStats;

static NamedTableDeltaStats named_table_delta_stats;

// The trace compares each planned view with the still-installed projection before either mode changes it.
static void named_table_delta_measure(const TextureTableRefresh *r, int delta, uint32_t clear_kinds) {
    NamedTableDeltaStats *s = &named_table_delta_stats;
    const uint64_t selected = (uint64_t)r->count * __builtin_popcount(r->kinds);
    ++s->full;
    const uint32_t clear_count = (uint32_t)__builtin_popcount(clear_kinds);
    const uint64_t prepared_in_clear = (uint64_t)r->count * __builtin_popcount(clear_kinds & r->kinds);
    s->default_checks += (uint64_t)VK_POOL_TEX * clear_count - (delta ? prepared_in_clear : 0);
    s->default_kind_checks_skipped += (uint64_t)VK_POOL_TEX * (VK_POOL_KINDS - clear_count);
    s->native_hold_calls += r->native_hold_calls;
    s->final_checks += selected;
    s->resolve_ns += r->plan_ns;
    s->prefix_all += r->prefix_all;
    s->prefix_partial += r->prefix_partial;
    s->prefix_miss += r->prefix_miss;
    s->prefix_views += r->prefix_views;
    s->prefix_capture_ns += r->prefix_capture_ns;
    s->prefix_samples += r->prefix_samples;
    s->prefix_sample_ns += r->prefix_sample_ns;
    s->resolve_sample_ns += r->resolve_sample_ns;
    for (uint32_t i = 0; i < r->count; ++i) {
        const TextureTableCell *cell = &r->cells[i];
        for (uint32_t kinds = r->kinds; kinds; kinds &= kinds - 1) {
            uint32_t k = (uint32_t)__builtin_ctz(kinds);
            uint32_t entry = k * VK_POOL_TEX + cell->id;
            const TextureTableView *view = &cell->views[k];
            int same_owner = named_table.holds[entry] == view->hold;
            int same = same_owner && PL.image[entry] == view->image && PL.view[entry] == view->view;
            s->unchanged_native += view->image && same;
            s->changed_native += view->image && !same;
            s->owner_changes += !same_owner;
        }
    }
}

static void named_table_delta_report(uint64_t frame, int delta) {
    NamedTableDeltaStats *s = &named_table_delta_stats;
    if (frame < s->next_frame) return;
    s->next_frame = frame + 60;
    rt_log("resource-core texture-table delta frame=%llu enabled=%d full=%llu default_checks=%llu final_checks=%llu "
           "unchanged_native=%llu changed_native=%llu owner_changes=%llu table_writes=%llu driver_writes=%llu "
           "whole_rewrites=%llu resolve_ns=%llu install_ns=%llu prefix_all=%llu prefix_partial=%llu "
           "prefix_miss=%llu prefix_views=%llu prefix_capture_ns=%llu prefix_samples=%llu prefix_sample_ns=%llu "
           "resolve_sample_ns=%llu default_kind_checks_skipped=%llu native_hold_calls=%llu",
        (unsigned long long)frame, delta, (unsigned long long)s->full, (unsigned long long)s->default_checks,
        (unsigned long long)s->final_checks, (unsigned long long)s->unchanged_native, (unsigned long long)s->changed_native,
        (unsigned long long)s->owner_changes, (unsigned long long)s->table_writes, (unsigned long long)s->driver_writes,
        (unsigned long long)s->whole_rewrites, (unsigned long long)s->resolve_ns, (unsigned long long)s->install_ns,
        (unsigned long long)s->prefix_all, (unsigned long long)s->prefix_partial, (unsigned long long)s->prefix_miss,
        (unsigned long long)s->prefix_views, (unsigned long long)s->prefix_capture_ns, (unsigned long long)s->prefix_samples,
        (unsigned long long)s->prefix_sample_ns, (unsigned long long)s->resolve_sample_ns,
        (unsigned long long)s->default_kind_checks_skipped, (unsigned long long)s->native_hold_calls);
}

static void named_table_install(VkExec *ex, int index, TextureTableRefresh *r) {
    if (PL.frame == r->frame) PL.frame_ns += r->plan_ns;
    uint64_t from = PL.set_synced[index];
    uint64_t before_writes = PL.logn;
    int take = PL.cur != index || PL.cur_fence != ex->fence;
    if (take) sampler_pool_observer_rotate(index);
    PL.cur = index;
    PL.set = PL.sets[index];
    PL.set_fence[index] = PL.cur_fence = ex->fence;
    if (take) PL.sealed = 0;
    if (!PL.publication[index]) PL.publication[index] = vk_texture_publication_create_indexed(VK_POOL_KINDS * VK_POOL_TEX);
    __atomic_store_n(&pool_ready_generation, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&pool_ready_authority, 0, __ATOMIC_RELEASE);
    vk_texture_lock();
    if (r->full || r->count || r->cut != named_table.cut || r->base) named_table_projection_changed();
    if (!named_table.installed) {
        pool_association_clear();
        pool_compatibility_drop(1);
        for (uint32_t id = 0; id < VK_POOL_TEX; id++) pool_hold(id, 0);
    }
    static int delta_mode;
    int delta = 0, trace = 0;
    uint64_t measured_at = 0, driver_before = 0, rewrites_before = 0;
    if (r->full) {
        if (!delta_mode) delta_mode = rt_knob("TEXTURE_TABLE_DELTA", "1") ? 2 : 1;
        delta = delta_mode == 2;
        trace = named_table_delta_trace_on();
        // The first named install initializes all default bindings. Until the named projection is
        // dropped, only its installed kinds can contain values other than the typed defaults.
        const uint32_t clear_kinds = delta && named_table.installed ? named_table.kinds : (1u << VK_POOL_KINDS) - 1;
        if (trace) {
            named_table_delta_measure(r, delta, clear_kinds);
            driver_before = PL.writes;
            rewrites_before = PL.rewrites;
            measured_at = kern_now_ns();
        }
        // Every prepared cell supplies its final value for each requested kind. Clear the omitted
        // entries here and let the install below compare the prepared entries with their old owners.
        uint64_t prepared[(VK_POOL_TEX + 63) / 64] = {0};
        for (uint32_t i = 0; delta && i < r->count; i++) {
            uint32_t id = r->cells[i].id;
            prepared[id / 64] |= UINT64_C(1) << (id % 64);
        }
        for (uint32_t kinds = clear_kinds; kinds; kinds &= kinds - 1) {
            uint32_t k = (uint32_t)__builtin_ctz(kinds);
            VkImageView fallback = named_table_default(k);
            int selected = (r->kinds & (1u << k)) != 0;
            for (uint32_t id = 0; id < VK_POOL_TEX; id++) {
                if (selected && (prepared[id / 64] & (UINT64_C(1) << (id % 64)))) continue;
                uint32_t entry = k * VK_POOL_TEX + id;
                VkTextureTableViewHold *old = named_table.holds[entry];
                named_table.holds[entry] = NULL;
                pool_set_image(k, id, VK_NULL_HANDLE, fallback);
                if (old) vk_texture_table_view_hold_release(old);
            }
        }
        for (uint32_t id = 0; id < VK_POOL_TEX; id++) {
            if (named_table.registrations[id]) texture_table_watch_set(&named_table.watch, id, (RcSourceRange){0}, (RcSourceRange){0});
            named_table.registrations[id] = 0;
        }
        memset(named_table.native_by_kind, 0, sizeof named_table.native_by_kind);
        memset(named_table.pending, 0, sizeof named_table.pending);
        memset(named_table.retry, 0, sizeof named_table.retry);
        named_table.live = named_table.backlog = named_table.retries = 0;
        vk_pool_frontier_reset(&named_table.frontier);
    }
    named_table.installed = 1;
    for (uint32_t i = 0; i < r->count; i++) {
        TextureTableCell *cell = &r->cells[i];
        for (uint32_t missing = cell->history_standins; missing; missing &= missing - 1) {
            RcRegistryPosition at = vk_exec_resource_position();
            vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_HISTORICAL_VIEW,
                .program=ex->prog ? ex->prog->serial : 0,.cell=cell->id,
                .format=cell->history_format,.binding=(uint32_t)__builtin_ctz(missing)}, at.scene,at.ordinal);
        }
        for (uint32_t pending = r->kinds; pending; pending &= pending - 1) {
            uint32_t k = (uint32_t)__builtin_ctz(pending);
            uint32_t entry = k * VK_POOL_TEX + cell->id;
            TextureTableView *view = &cell->views[k];
            VkTextureTableViewHold *old = named_table.holds[entry];
            named_table.holds[entry] = view->hold;
            view->hold = NULL;
            if (!r->full) named_table.native_by_kind[k] -= PL.image[entry] != VK_NULL_HANDLE;
            named_table.native_by_kind[k] += view->image != VK_NULL_HANDLE;
            // The selected source can change custody while the Vulkan image and view stay equal.
            // Send that new use through the same descriptor history as a changed Vulkan view.
            if (old != named_table.holds[entry] && PL.image[entry] == view->image && PL.view[entry] == view->view)
                pool_write(k, cell->id, view->view, VK_NULL_HANDLE);
            else pool_set_image(k, cell->id, view->image, view->view);
            if (old) vk_texture_table_view_hold_release(old);
        }
        named_table.live -= named_table.registrations[cell->id] != 0;
        named_table.live += cell->registration != 0;
        named_table.registrations[cell->id] = cell->registration;
        named_table.authored[cell->id] = cell->authored;
        named_table.resolved[cell->id] = cell->resolved;
        named_table_retry_cell(cell->id, cell->retry);
        if (!texture_table_watch_set(&named_table.watch, cell->id, cell->authored, cell->resolved))
            named_table.dirty[cell->id / 64] |= UINT64_C(1) << (cell->id % 64);
        else named_table.dirty[cell->id / 64] &= ~(UINT64_C(1) << (cell->id % 64));
        if (cell->refresh_by.scene) vk_pool_frontier_set(&named_table.frontier, cell->id, cell->refresh_by.ordinal);
        else vk_pool_frontier_remove(&named_table.frontier, cell->id);
    }
    if (named_table.cut) vk_texture_table_cut_release_locked(named_table.cut);
    named_table.cut = r->cut;
    r->cut = NULL;
    if (r->count) named_table.sampled_retry_frame = r->frame;
    pool_note_load(named_table.backlog, PL.frame);
    named_table.kinds = r->kinds;
    named_table.position = vk_exec_resource_position();
    named_table.epoch = vk_texture_epoch();
    if (r->changed && !++named_table.sequence) rt_fatal("vk: texture table generation exhausted");
    if (named_table.set_sequence[index] != named_table.sequence || PL.set_rebuild[index]) {
        if (!++named_table.physical_generation) rt_fatal("vk: texture table set generation exhausted");
        named_table.set_generation[index] = named_table.physical_generation;
    }
    if (take || PL.set_rebuild[index] || from != before_writes) pool_catch_up(from, before_writes);
    else pool_flush();
    PL.set_synced[index] = PL.logn;
    named_table.set_sequence[index] = named_table.sequence;
    PL.ready = 1;
    PL.wanted_reconcile = 0;
    vk_texture_unlock();
    if (trace) {
        NamedTableDeltaStats *s = &named_table_delta_stats;
        s->install_ns += kern_now_ns() - measured_at;
        s->table_writes += PL.logn - before_writes;
        s->driver_writes += PL.writes - driver_before;
        s->whole_rewrites += PL.rewrites - rewrites_before;
        named_table_delta_report(r->frame, delta);
    }
    named_table_base_release(r->base);
    free(r->cells);
    *r = (TextureTableRefresh){0};
}

