"""Keep the original prepared texture views when a named descriptor read parks for capacity."""


def header(text, replace):
    text = replace(text, 'VK_TEXTURE_TABLE_WAIT_TURN, VK_TEXTURE_TABLE_UPLOAD_RETRY, VK_TEXTURE_TABLE_CAPACITY,',
        'VK_TEXTURE_TABLE_WAIT_TURN, VK_TEXTURE_TABLE_UPLOAD_RETRY, VK_TEXTURE_TABLE_CAPACITY,\n'
        '    VK_TEXTURE_TABLE_HISTORY_UNAVAILABLE,')
    return replace(text, 'uint64_t vk_texture_table_source_serial_locked(void);',
        '''int vk_texture_table_prefix_view_locked(const VkTextureTableCut *, uint32_t cell, uint64_t registration,
                                       VkImage, const VkTextureTableViewHold *);
uint64_t vk_texture_table_source_serial_locked(void);''')


def sample(text, replace):
    text = replace(text, '// Resolve exactly the descriptor in the authored cut',
        '''// A prefix may keep an already selected immutable CPU material. Certify the exact cell and
// its selected material at the original operation before any later registration can intervene.
int vk_texture_table_prefix_view_locked(const VkTextureTableCut *cut, uint32_t cell, uint64_t registration,
        VkImage image, const VkTextureTableViewHold *held) {
    const ImageTableRegistration *selected = image_table_registration_find(&texture_table_registrations,
        cut->members->identity.incarnation, cell, &cut->registrations);
    if (!selected || selected->finalized || selected->handle.id != registration || !held || !held->material)
        return 0;
    TexKey key;
    make_key(&selected->descriptor, &key);
    Tex *entry = nvn_hm_get(&by_key, &key);
    return entry && entry->t.serial == selected->descriptor.serial && !entry->released && !entry->superseded &&
        !entry->overwritten && !entry->retiring && !entry->up_retry && !entry->pub.gone &&
        entry->pub.image == image && !entry->pub.gpu_owned && from_storage(entry) &&
        entry->material == held->material->use.instance && entry->material->ready &&
        entry->material->resident.image == image && source_binding_current(entry);
}

// Resolve exactly the descriptor in the authored cut''')
    return replace(text, '    out->gpu = nvn_gpu_only(out->authored.offset);',
        '''    out->gpu = nvn_gpu_only(out->authored.offset);
    if (!vk_texture_table_cut_current_locked(cut) &&
        image_table_registration_find(&texture_table_registrations, cut->members->identity.incarnation,
                                      cell, NULL) != selected) {
        // A superseded cell without an admitted view cannot recover its bytes from a live address.
        // The descriptor planner can still consume the exact lease captured before suspension.
        out->outcome = VK_TEXTURE_TABLE_HISTORY_UNAVAILABLE;
        RcRegistryPosition at = vk_exec_resource_position();
        if (at.ordinal < UINT64_MAX) out->refresh_by = (RcRegistryPosition){at.scene, at.ordinal + 1};
        return VK_TEXTURE_SAMPLE_READY;
    }''')


def table(text, replace):
    text = replace(text, '''typedef struct {
    NamedTableBaseCell *cells;''', '''struct NamedTableBase {
    NamedTableBaseCell *cells;''')
    text = replace(text, '} NamedTableBase;\n\nstruct TextureTableRefresh', '};\n\nstruct TextureTableRefresh')
    text = replace(text, '''static NamedTableBase *named_table_base_capture(void) {
    NamedTableBase *base = named_table.frozen;''',
        '''static NamedTableBase *named_table_base_capture(const VkTextureTableCut *prefix) {
    if (prefix && (!named_table.installed ||
        vk_texture_table_cut_pool(prefix) != vk_texture_table_cut_pool(named_table.cut))) return NULL;
    NamedTableBase *base = prefix ? NULL : named_table.frozen;''')
    text = replace(text, '                if (base->nviews == views)',
        '''                if (prefix && !vk_texture_table_prefix_view_locked(prefix, id, cell->registration,
                        PL.image[entry], named_table.holds[entry])) continue;
                if (base->nviews == views)''')
    text = replace(text, '''                cell->view_count++;
            }
        }
        named_table.frozen = base;''',
        '''                cell->view_count++;
            }
            if (prefix && !cell->view_count) base->ncells--;
        }
        if (prefix) {
            if (base->ncells) return base;
            named_table_base_release(base);
            return NULL;
        }
        named_table.frozen = base;''')
    text = replace(text, 'r->base = named_table_base_capture();', 'r->base = named_table_base_capture(NULL);')
    assert text.count('[VK_TEXTURE_TABLE_CAPACITY + 1]') == 2
    text = text.replace('[VK_TEXTURE_TABLE_CAPACITY + 1]', '[VK_TEXTURE_TABLE_HISTORY_UNAVAILABLE + 1]')
    text = replace(text, '"upload-retry", "shared-capacity",',
                         '"upload-retry", "shared-capacity", "history-unavailable",')
    text = replace(text, 'static int named_table_resolve(const VkTextureTableCut *cut,',
        '''static uint32_t named_table_apply_prefix(const VkTextureTableCut *cut, VkExec *ex, uint32_t kinds,
                                         TextureTableCell *cell) {
    const NamedTableBase *base = ex->dc->table_prefix_base;
    if (!base || cut != ex->dc->table_prefix_cut) return 0;
    uint32_t lo = 0, hi = base->ncells;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (base->cells[mid].id < cell->id) lo = mid + 1;
        else hi = mid;
    }
    if (lo == base->ncells || base->cells[lo].id != cell->id) return 0;
    const NamedTableBaseCell *old = &base->cells[lo];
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
    const RcRegistryPosition at = vk_exec_resource_position();
    if (at.ordinal < UINT64_MAX) cell->refresh_by = (RcRegistryPosition){at.scene, at.ordinal + 1};
    if (rt_knob("TEXTURE_TABLE_TRACE", "0"))
        rt_log("resource-core texture-table prefix-retained cell=%u registration=%llu scene=%llu ordinal=%llu",
               cell->id, (unsigned long long)cell->registration,
               (unsigned long long)at.scene, (unsigned long long)at.ordinal);
    return retained;
}

static int named_table_resolve(const VkTextureTableCut *cut,''')
    text = replace(text, '''    VkTextureTableSample sample;
    int status = vk_texture_table_sample_locked''',
        '''    const uint32_t retained = named_table_apply_prefix(cut, ex, kinds, cell);
    if (retained == kinds) {
        cell->resolved_view = 1;
        return VK_TEXTURE_SAMPLE_READY;
    }
    VkTextureTableSample sample;
    int status = vk_texture_table_sample_locked''')
    text = replace(text, '''    cell->resolved = sample.resolved;
    cell->refresh_by = sample.refresh_by;''',
        '''    if (!retained) {
        cell->resolved = sample.resolved;
        cell->refresh_by = sample.refresh_by;
    }''')
    text = replace(text, '''    for (uint32_t pending = kinds; pending; pending &= pending - 1) {
        uint32_t kind = (uint32_t)__builtin_ctz(pending);
        uint16_t type = pool_kind_type((int)kind);''',
        '''    for (uint32_t pending = kinds & ~retained; pending; pending &= pending - 1) {
        uint32_t kind = (uint32_t)__builtin_ctz(pending);
        uint16_t type = pool_kind_type((int)kind);''')
    return replace(text, '''    r.full = !named_table.installed || named_table.kinds != r.kinds ||''',
        '''    r.full = ex->dc->table_prefix_base || !named_table.installed || named_table.kinds != r.kinds ||''')


def draw(text, replace):
    text = replace(text, 'typedef struct TextureTableRefresh TextureTableRefresh;',
        '''typedef struct TextureTableRefresh TextureTableRefresh;
typedef struct NamedTableBase NamedTableBase;''')
    text = replace(text, '    VkTextureTableCut *table_prefix_cut;',
        '''    VkTextureTableCut *table_prefix_cut;
    NamedTableBase *table_prefix_base;''')
    text = replace(text, 'static void table_prefix_dispose(DrawCtx *draw) {',
        '''static void table_prefix_release_base(DrawCtx *draw) {
    named_table_base_release(draw->table_prefix_base);
    draw->table_prefix_base = NULL;
}

// The prefix captures the original registration and any already-proved immutable views together.
static void table_prefix_capture(DrawCtx *draw, const VkExec *ex) {
    vk_texture_lock();
    draw->table_prefix_cut = vk_texture_table_cut_locked(ex->tex_pool);
    if (draw->table_prefix_cut) draw->table_prefix_base = named_table_base_capture(draw->table_prefix_cut);
    vk_texture_unlock();
}

static void table_prefix_dispose(DrawCtx *draw) {
    table_prefix_release_base(draw);''')
    text = replace(text, '''    DrawCtx *draw = ex->dc;
    vk_texture_lock();
    draw->table_prefix_cut = vk_texture_table_cut_locked(ex->tex_pool);
    vk_texture_unlock();''',
        '''    DrawCtx *draw = ex->dc;
    table_prefix_capture(draw, ex);''')
    return replace(text, '            draw->table_prefix = TABLE_PREFIX_IDLE;',
        '''            table_prefix_release_base(draw);
            draw->table_prefix = TABLE_PREFIX_IDLE;''')
