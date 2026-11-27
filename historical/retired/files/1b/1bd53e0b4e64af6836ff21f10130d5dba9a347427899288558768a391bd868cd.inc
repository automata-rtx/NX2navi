static void named_table_base_release(NamedTableBase *base) {
    if (!base || __atomic_sub_fetch(&base->refs, 1, __ATOMIC_ACQ_REL)) return;
    for (uint32_t i = 0; i < base->nviews; ++i) vk_texture_table_view_hold_release(base->views[i].selected.hold);
    free(base->by_cell);
    free(base->views);
    free(base->cells);
    free(base);
}

static NamedTableBase *named_table_base_capture(const VkTextureTableCut *prefix) {
    if (prefix && (!named_table.installed ||
        vk_texture_table_cut_pool(prefix) != vk_texture_table_cut_pool(named_table.cut))) return NULL;
    NamedTableBase *base = prefix ? NULL : named_table.frozen;
    if (!base) {
        const int measure = prefix && rt_knob("TEXTURE_TABLE_DELTA_TRACE", "0");
        const uint64_t capture_start = measure ? kern_now_ns() : 0;
        base = calloc(1, sizeof *base);
        if (!base) rt_fatal("vk: retaining named texture table projection");
        base->refs = 1;
        base->epoch = named_table.projection_epoch;
        base->measure_prefix = measure;
        if (prefix && rt_knob("TEXTURE_TABLE_PREFIX_INDEX", "1")) {
            _Static_assert(VK_POOL_TEX <= UINT16_MAX, "named prefix index capacity");
            base->by_cell = calloc(VK_POOL_TEX, sizeof *base->by_cell);
            if (base->by_cell) base->trace_prefix = rt_knob("TEXTURE_TABLE_TRACE", "0") != 0;
        }
        uint32_t views = 0;
        for (uint32_t kind = 0; kind < VK_POOL_KINDS; ++kind) views += named_table.native_by_kind[kind];
        if (named_table.live) base->cells = calloc(named_table.live, sizeof *base->cells);
        if (views) base->views = calloc(views, sizeof *base->views);
        if ((named_table.live && !base->cells) || (views && !base->views))
            rt_fatal("vk: retaining named texture table members");
        for (uint32_t id = 0; id < VK_POOL_TEX; ++id) {
            if (!named_table.registrations[id]) continue;
            NamedTableBaseCell *cell = &base->cells[base->ncells++];
            *cell = (NamedTableBaseCell){.id = id, .registration = named_table.registrations[id],
                .authored = named_table.authored[id], .resolved = named_table.resolved[id],
                .retry = named_table.retry[id], .first_view = base->nviews};
            if (named_table.frontier.at[id])
                cell->refresh_by = (RcRegistryPosition){named_table.position.scene, named_table.frontier.deadline[id]};
            for (uint32_t pending = named_table.kinds; pending; pending &= pending - 1) {
                uint32_t kind = (uint32_t)__builtin_ctz(pending);
                uint32_t entry = kind * VK_POOL_TEX + id;
                if (!PL.image[entry] || !named_table.holds[entry]) continue;
                if (prefix && !vk_texture_table_prefix_view_locked(prefix, id, cell->registration,
                        PL.image[entry], named_table.holds[entry])) continue;
                if (base->nviews == views) rt_fatal("vk: inconsistent named texture table view count");
                NamedTableBaseView *view = &base->views[base->nviews++];
                *view = (NamedTableBaseView){{PL.image[entry], PL.view[entry], named_table.holds[entry]}, kind};
                vk_texture_table_view_hold_retain(view->selected.hold);
                cell->view_count++;
            }
            if (prefix && !cell->view_count) base->ncells--;
            else if (base->by_cell) base->by_cell[id] = (uint16_t)base->ncells;
        }
        if (prefix) {
            if (measure) base->capture_ns = kern_now_ns() - capture_start;
            if (base->ncells) return base;
            named_table_base_release(base);
            return NULL;
        }
        named_table.frozen = base;
    }
    __atomic_add_fetch(&base->refs, 1, __ATOMIC_RELAXED);
    return base;
}

static const NamedTableBaseCell *named_table_prefix_cell(const NamedTableBase *base, uint32_t id) {
    if (base->by_cell) {
        uint16_t index = base->by_cell[id];
        return index ? &base->cells[index - 1] : NULL;
    }
    uint32_t lo = 0, hi = base->ncells;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (base->cells[mid].id < id) lo = mid + 1;
        else hi = mid;
    }
    if (lo == base->ncells || base->cells[lo].id != id) return NULL;
    return &base->cells[lo];
}

static uint32_t named_table_apply_prefix(const NamedTableBase *base, RcRegistryPosition at, uint32_t kinds,
                                         TextureTableCell *cell) {
    if (!base) return 0;
    const NamedTableBaseCell *old = named_table_prefix_cell(base, cell->id);
    if (!old) return 0;
    uint32_t retained = 0;
    for (uint32_t i = 0; i < old->view_count; i++) {
        const NamedTableBaseView *view = &base->views[old->first_view + i];
        if (!(kinds & (1u << view->kind))) continue;
        TextureTableView *current = &cell->views[view->kind];
        *current = view->selected;
        vk_texture_table_view_hold_retain(current->hold);
        retained |= 1u << view->kind;
    }
    if (!retained) return 0;
    cell->registration = old->registration;
    cell->authored = old->authored;
    cell->resolved = old->resolved;
    if (at.ordinal < UINT64_MAX) cell->refresh_by = (RcRegistryPosition){at.scene, at.ordinal + 1};
    if (base->by_cell ? base->trace_prefix : rt_knob("TEXTURE_TABLE_TRACE", "0"))
        rt_log("resource-core texture-table prefix-retained cell=%u registration=%llu scene=%llu ordinal=%llu",
               cell->id, (unsigned long long)cell->registration,
               (unsigned long long)at.scene, (unsigned long long)at.ordinal);
    return retained;
}

