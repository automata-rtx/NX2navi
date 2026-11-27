"""Give the original compatibility pool cells the same selected owner as named cells."""


def header(text, replace):
    old = "void vk_texture_create_budget_locked(int n);"
    first = text.index(old)
    return text[:first] + '''void vk_texture_pool_work_begin_locked(uint64_t deadline);
void vk_texture_pool_work_end_locked(void);
''' + text[text.index('int vk_texture_create_deferred_locked', first):]


def texture(text, replace):
    start = text.index('// Entry creation budget of slot lookups')
    end = text.index('#define WANT_PER_FRAME', start)
    text = text[:start] + '''static _Thread_local NamedTextureWork compatibility_pool_work;

// A shader-sampled stand-in can request bounded urgent preparation in either descriptor pool route.
''' + text[end:]
    start = text.index('void vk_texture_create_budget_locked')
    end = text.index('// NX2NAVI_TEX_STALE_KEPT', start)
    text = text[:start] + '''void vk_texture_pool_work_begin_locked(uint64_t deadline) {
    if (named_texture_work) rt_fatal("vk: nested descriptor-pool preparation");
    compatibility_pool_work = (NamedTextureWork){.deadline = deadline};
    named_texture_work = &compatibility_pool_work;
}

void vk_texture_pool_work_end_locked(void) {
    if (named_texture_work != &compatibility_pool_work) rt_fatal("vk: missing descriptor-pool preparation");
    named_texture_work = NULL;
}

int vk_texture_create_deferred_locked(void) {
    if (named_texture_work != &compatibility_pool_work) return 0;
    const NamedTextureWork previous = compatibility_pool_work;
    compatibility_pool_work = (NamedTextureWork){.deadline = previous.deadline};
    return previous.yielded || previous.pressure != RC_ADMISSION_OK || previous.held_capacity;
}

''' + text[end:]
    start = text.index('        } else if (create_budget < 0) e = entry_of(&s->t);')
    end = text.index('        if (e) s->cwant = 0;', start)
    return text[:start] + '        } else e = entry_of(&s->t);\n' + text[end:]


def draw(text, replace):
    start = text.index('static int pool_create_budget(void)')
    end = text.index('static uint64_t pool_create_ns', start)
    text = text[:start] + '''// Optional texture preparation shares one frame window across both pool projections.
''' + text[end:]
    text = replace(text, 'static uint32_t pool_defer[VK_POOL_TEX];',
        '''static uint64_t pool_creation_deadline(void) {
    const uint64_t window = pool_create_ns();
    return window ? kern_now_ns() + (PL.frame_ns < window ? window - PL.frame_ns : 0) : 0;
}

static uint32_t pool_defer[VK_POOL_TEX];''')
    text = replace(text, 'static void named_table_forget(void);',
        '''// Current compatibility projection. Each set adopts its own immutable exact selected use.
// This stores physical generations only. No authored registration is synthesized for an unnamed cut.
static VkTextureTableViewHold **pool_compatibility_views;
static uint32_t pool_compatibility_live;

static int pool_compatibility_drop(int all) {
    if (!pool_compatibility_views) return 0;
    int changed = 0;
    vk_texture_lock();
    for (uint32_t i = 0; i < VK_POOL_TEX * VK_POOL_KINDS; i++) {
        VkTextureTableViewHold *held = pool_compatibility_views[i];
        if (!held || (!all && !vk_texture_table_view_retired_locked(held))) continue;
        pool_compatibility_views[i] = NULL;
        vk_texture_table_view_hold_release(held);
        pool_compatibility_live--;
        changed = 1;
    }
    vk_texture_unlock();
    if (all) {
        free(pool_compatibility_views);
        pool_compatibility_views = NULL;
    }
    return changed;
}

static void named_table_forget(void);''')
    text = replace(text, '    sampler_publication_shutdown();\n    named_table_forget();',
        '''    sampler_publication_shutdown();
    pool_compatibility_drop(1);
    named_table_forget();''')
    text = replace(text, '''        if (named_table_view(entry, &held))
            vk_texture_publication_update_table(PL.publication[owner], entry, PL.image[entry], held);
        else vk_texture_publication_update(PL.publication[owner], entry, PL.image[entry]);''',
        '''        if (!named_table_view(entry, &held) && pool_compatibility_views)
            held = pool_compatibility_views[entry];
        if (PL.image[entry] && !held) rt_fatal("vk: pooled image publication lost its selected owner");
        vk_texture_publication_update_table(PL.publication[owner], entry, PL.image[entry], held);''')
    text = replace(text, '// Writes an image entry to the current publication.',
        '''static void pool_set_compatibility_image(uint32_t kind, uint32_t id, VkImage image, VkImageView view) {
    const uint32_t entry = kind * VK_POOL_TEX + id;
    if (image && !pool_compatibility_views) {
        pool_compatibility_views = calloc(VK_POOL_TEX * VK_POOL_KINDS, sizeof *pool_compatibility_views);
        if (!pool_compatibility_views) rt_fatal("vk: compatibility descriptor projection allocation failed");
    }
    VkTextureTableViewHold *old = pool_compatibility_views ? pool_compatibility_views[entry] : NULL;
    VkTextureTableViewHold *held = image ? vk_texture_table_view_hold_locked(image) : NULL;
    if (image && !held) rt_fatal("vk: compatibility descriptor lost its physical image");
    if (pool_compatibility_views) pool_compatibility_views[entry] = held;
    pool_compatibility_live += (held != NULL) - (old != NULL);
    if (old != held && PL.image[entry] == image && PL.view[entry] == view)
        pool_write(kind, id, view, VK_NULL_HANDLE);
    else pool_set_image(kind, id, image, view);
    vk_texture_table_view_hold_release(old);
}

// Writes an image entry to the current publication.''')
    text = replace(text, 'pool_set_image((uint32_t)k, id, m->image[k], m->view[k]);',
                         'pool_set_compatibility_image((uint32_t)k, id, m->image[k], m->view[k]);')
    text = replace(text, '''    for (int k = 0; k < VK_POOL_KINDS; k++) {
        if (!(mask >> k & 1)) continue;
        GfxShaderRes r = {0};
        r.type = pool_kind_type(k);
        VkDescriptorImageInfo ii;
        VkImage img;
        tex_info_full(ex, &r, tok ? id | 1ull << 63 : 0, 0, 1, &ii, &img, 0);
        pool_set_image((uint32_t)k, id, img, ii.imageView);
    }''',
        '''    view_t authored_view;
    int has_view = 0;
    const VkTexImage *chosen = tok && mask ? vk_texture_by_id_locked((int)id, &authored_view, &has_view) : NULL;
    for (int k = 0; k < VK_POOL_KINDS; k++) {
        if (!(mask >> k & 1)) continue;
        const uint16_t type = pool_kind_type(k);
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = chosen ? get_view_actual(ex, chosen, &authored_view, has_view, type, 0, &image,
                                                    flat3d_pool_consuming) : VK_NULL_HANDLE;
        if (!view) {
            image = VK_NULL_HANDLE;
            view = Z.img[dummy_index(res_view_type(type), (type & 0x200) != 0)].view;
        }
        pool_set_compatibility_image((uint32_t)k, id, image, view);
    }''')
    text = replace(text, '    int again = 0, changed = 0;\n    plat_mutex_lock(&pool_mt);',
        '''    int again = 0;
    plat_mutex_lock(&pool_mt);
    int changed = pool_compatibility_drop(0);''')
    text = replace(text, '        uint64_t part = sampler_publication_bind(index, info, ex, named_images);',
        '''        uint64_t part = sampler_publication_bind(index, info, ex, named_images);
        if (!named_images && pool_compatibility_live && rt_knob("POOL_COMPATIBILITY_OBS", "0")) {
            static unsigned reports[2];
            const unsigned world = frame_step_world_us() >= 0;
            if (reports[world] < 4) {
                const RcRegistryPosition position = vk_exec_resource_position();
                const NvnTexturePoolIdentity pool = nvn_texture_pool_publication_identity(ex->tex_pool);
                reports[world]++;
                rt_log("resource-core pool-compatibility selected world=%u scene=%llu ordinal=%llu part=%llu "
                       "set=%u authored_pool=%llu live_views=%u", world, (unsigned long long)position.scene,
                    (unsigned long long)position.ordinal, (unsigned long long)part, (unsigned)index,
                    (unsigned long long)pool.incarnation, pool_compatibility_live);
            }
        }''')
    text = replace(text, 'for(uint32_t k=0;k<VK_POOL_KINDS;k++)if(kinds>>k&1)pool_set_image(k,id,a->image[k],a->view[k]);',
        'for(uint32_t k=0;k<VK_POOL_KINDS;k++)if(kinds>>k&1)pool_set_compatibility_image(k,id,a->image[k],a->view[k]);')
    text = replace(text, 'static void pool_reconcile_wanted(VkExec *ex, uint32_t used, int n, int spent) {',
                         'static void pool_reconcile_wanted(VkExec *ex, uint32_t used, int n) {')
    text = replace(text, '    vk_texture_create_budget_locked(spent ? 0 : pool_create_budget());\n    for', '    for')
    text = replace(text, '        vk_texture_create_budget_locked(spent ? 0 : pool_create_budget());\n', '')
    text = replace(text, '    vk_texture_create_budget_locked(-1);\n    PL.dirty_pos', '    PL.dirty_pos')
    text = replace(text, '        vk_texture_create_budget_locked(-1);\n', '')
    text = replace(text, 'pool_reconcile_wanted(ex, used, n, spent);', 'pool_reconcile_wanted(ex, used, n);')
    text = replace(text, '    int retry = 0;   // slots whose texture the creation budget left',
        '''    vk_texture_pool_work_begin_locked(pool_creation_deadline());
    int retry = 0;   // slots whose texture the creation budget left''')
    return replace(text, '    vk_texture_pool_ctx(0);',
        '''    vk_texture_pool_work_end_locked();
    vk_texture_pool_ctx(0);''')


def named(text, replace):
    start = text.index('    uint64_t limit = pool_create_ns();')
    end = text.index('    plat_mutex_unlock(&pool_mt);', start)
    text = text[:start] + '    r->creation_deadline = pool_creation_deadline();\n' + text[end:]
    return replace(text, '    if (!named_table.installed) {\n        pool_association_clear();',
        '''    if (!named_table.installed) {
        pool_association_clear();
        pool_compatibility_drop(1);''')
