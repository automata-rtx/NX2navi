enum {
    VK_TEXTURE_TABLE_MATERIAL, VK_TEXTURE_TABLE_UNREGISTERED, VK_TEXTURE_TABLE_UNSUPPORTED,
    VK_TEXTURE_TABLE_UNMAPPED, VK_TEXTURE_TABLE_DISUSED, VK_TEXTURE_TABLE_BUDGET,
    VK_TEXTURE_TABLE_NATIVE_MISSING, VK_TEXTURE_TABLE_MISSING_VIEW, VK_TEXTURE_TABLE_WRONG_KIND,
    VK_TEXTURE_TABLE_OLD_MAPPING, VK_TEXTURE_TABLE_NO_HOLD, VK_TEXTURE_TABLE_WAIT_TURN, VK_TEXTURE_TABLE_UPLOAD_RETRY,
};
typedef struct {
    VkImage image;
    VkImageView view;
    VkNativeImageHold *native;
} TextureTableView;

typedef struct {
    uint32_t id;
    uint64_t registration;
    RcSourceRange authored, resolved;
    RcRegistryPosition refresh_by;
    TextureTableView views[VK_POOL_KINDS];
    uint8_t resolved_view, retry, cold;
} TextureTableCell;

struct TextureTableRefresh {
    VkTextureTableCut *cut;
    TextureTableCell *cells;
    RcRegistryPosition position;
    uint32_t count, kinds, cold, failed_cell;
    uint64_t frame, plan_ns;
    int creation_budget;
    uint8_t spent;
    uint8_t full, changed, wait_turn, failure, replay;
};

static struct {
    VkTextureTableCut *cut;
    TextureTableWatch watch;
    VkPoolFrontier frontier;
    RcRegistryPosition position;
    uint64_t sequence, set_sequence[POOL_SETS], physical_generation, set_generation[POOL_SETS];
    uint32_t kinds, epoch, live, backlog, retries;
    uint32_t native_by_kind[VK_POOL_KINDS];
    uint64_t sampled_retry_frame;
    uint8_t retry[VK_POOL_TEX];
    uint64_t pending[(VK_POOL_TEX + 63) / 64];
    uint64_t dirty[(VK_POOL_TEX + 63) / 64];
    uint64_t registrations[VK_POOL_TEX];
    RcSourceRange authored[VK_POOL_TEX], resolved[VK_POOL_TEX];
    VkNativeImageHold *holds[VK_POOL_TEX * VK_POOL_KINDS];
    int installed;
} named_table;

static void named_table_dirty(uint32_t cell, void *unused) {
    (void)unused;
    named_table.dirty[cell / 64] |= UINT64_C(1) << (cell % 64);
}

static void named_table_retry_cell(uint32_t id, uint8_t reason) {
    const uint8_t old = named_table.retry[id];
    const uint64_t bit = UINT64_C(1) << (id % 64);
    named_table.backlog -= old == VK_TEXTURE_TABLE_BUDGET;
    named_table.backlog += reason == VK_TEXTURE_TABLE_BUDGET;
    named_table.retries -= old != 0;
    named_table.retries += reason != 0;
    named_table.retry[id] = reason;
    if (reason) named_table.pending[id / 64] |= bit;
    else named_table.pending[id / 64] &= ~bit;
}

static void named_table_release_cell(TextureTableCell *cell) {
    for (uint32_t k = 0; k < VK_POOL_KINDS; k++) {
        if (cell->views[k].native) vk_native_image_release(cell->views[k].native);
    }
}

static void named_table_retry_save(VkExec *ex, TextureTableRefresh *r) {
    if (!r->full) {
        if (named_table.live) {
            TextureTableCell *cells = realloc(r->cells, (r->count + named_table.live) * sizeof *cells);
            if (!cells) rt_fatal("vk: retaining deferred named texture table");
            r->cells = cells;
        }
        for (uint32_t id = 0; id < VK_POOL_TEX; id++) {
            if (!named_table.registrations[id] || ((named_table.dirty[id / 64] >> (id % 64)) & 1)) continue;
            TextureTableCell *cell = &r->cells[r->count++];
            *cell = (TextureTableCell){.id = id, .registration = named_table.registrations[id],
                .authored = named_table.authored[id], .resolved = named_table.resolved[id], .resolved_view = 1,
                .retry = named_table.retry[id]};
            if (named_table.frontier.at[id])
                cell->refresh_by = (RcRegistryPosition){r->position.scene, named_table.frontier.deadline[id]};
            for (uint32_t pending = r->kinds; pending; pending &= pending - 1) {
                uint32_t kind = (uint32_t)__builtin_ctz(pending);
                uint32_t i = kind * VK_POOL_TEX + id;
                cell->views[kind] = (TextureTableView){PL.image[i], PL.view[i], named_table.holds[i]};
                vk_native_image_retain(cell->views[kind].native);
            }
        }
        r->full = 1;
    }
    TextureTableRefresh *retry = malloc(sizeof *retry);
    if (!retry) rt_fatal("vk: retaining deferred named texture table cut");
    *retry = *r;
    retry->failure = 0;
    retry->replay = 1;
    ex->dc->table_retry = retry;
    *r = (TextureTableRefresh){.failure = VK_TEXTURE_SAMPLE_DEFERRED};
}

static int named_table_matches(int index, const TextureTableRefresh *refresh) {
    return refresh->cut && !refresh->changed && named_table.set_sequence[index] == named_table.sequence;
}

static void named_table_compare(TextureTableRefresh *r) {
    if (!r->cut) return;
    r->changed = r->full || r->cut != named_table.cut;
    for (uint32_t i = 0; !r->changed && i < r->count; i++) {
        const TextureTableCell *cell = &r->cells[i];
        for (uint32_t pending = r->kinds; pending; pending &= pending - 1) {
            uint32_t k = (uint32_t)__builtin_ctz(pending);
            uint32_t entry = k * VK_POOL_TEX + cell->id;
            const TextureTableView *view = &cell->views[k];
            if (PL.image[entry] != view->image || PL.view[entry] != view->view || named_table.holds[entry] != view->native) {
                r->changed = 1;
                break;
            }
        }
    }
}


static unsigned resolved;
static int named_table_resolve(const VkTextureTableCut *cut, VkExec *ex, uint32_t kinds, TextureTableCell *cell, int *budget) {
    assert(budget && *cut == 1 && ex->dc && kinds == 4 && cell->id == 19);
    if (++resolved == 1) return VK_TEXTURE_SAMPLE_DEFERRED;
    cell->resolved_view = 1;
    return VK_TEXTURE_SAMPLE_READY;
}
static int named_table_resolve_pending(VkExec *ex, TextureTableRefresh *r) {
    for (uint32_t i = 0; i < r->count; i++) {
        TextureTableCell *cell = &r->cells[i];
        if (cell->resolved_view) continue;
        int status = named_table_resolve(r->cut, ex, r->kinds, cell, &r->creation_budget);
        if (status == VK_TEXTURE_SAMPLE_READY) { r->cold += cell->cold; continue; }
        named_table_release_cell(cell);
        memset(cell->views, 0, sizeof cell->views);
        r->failure = (uint8_t)status;
        r->failed_cell = cell->id;
        return 0;
    }
    return 1;
}

static void named_table_schedule_pending(const TextureTableRefresh *r) {
    if (!named_table.retries) return;
    const int later_frame = named_table.sampled_retry_frame != r->frame;
    if (!later_frame && !r->creation_budget) return;
    for (uint32_t word = 0; word < (VK_POOL_TEX + 63) / 64; word++) {
        for (uint64_t left = named_table.pending[word]; left; left &= left - 1) {
            uint32_t id = word * 64 + (uint32_t)__builtin_ctzll(left);
            if (later_frame || named_table.retry[id] == VK_TEXTURE_TABLE_BUDGET) named_table_dirty(id, NULL);
        }
    }
}

static void cpu_sample_draw_end_attempt(DrawCtx *draw) {
    if (!draw->cpu_sample_count) return;
    if (!vk_texture_deferred()) {
        cpu_sample_draw_release(draw);
        return;
    }
    // A named table may defer after the direct descriptors were acquired. Keep the same exact reads
    // through that operation's retry, alongside the existing converted-read continuation.
    vk_texture_lock();
    uint32_t retained = 0;
    for (uint32_t i = 0; i < draw->cpu_sample_count; i++) {
        CpuDrawSample *sample = &draw->cpu_samples[i];
        if (sample->read.astc_policy || draw->table_retry) draw->cpu_samples[retained++] = *sample;
        else vk_cpu_sample_release_locked(&sample->read);
    }
    vk_texture_unlock();
    draw->cpu_sample_count = retained;
    draw->cpu_sample_retry = retained != 0;
}

