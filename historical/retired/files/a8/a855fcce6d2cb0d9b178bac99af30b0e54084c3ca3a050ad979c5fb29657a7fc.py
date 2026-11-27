"""Make linked libraries depend on real build and fast-pipeline borrowers."""

import re


def pipeline(text, replace):
    text = replace(text, '    VkPipelineUse fast_use, final_use, compute_use;',
                   '    VkPipelineUse fast_use, final_use, compute_use;\n    struct Lib *fast_libraries[4];')
    text = replace(text, '''static void graphics_fast_publish(Pipe *p, VkPipeline pipe) {
    p->fast = pipe;''', '''static void library_release(struct Lib *);

static void graphics_fast_publish(Pipe *p, VkPipeline pipe, struct Lib *const libraries[4]) {
    p->fast = pipe;
    memcpy(p->fast_libraries, libraries, sizeof p->fast_libraries);''')
    text = replace(text, '''    p->fast = VK_NULL_HANDLE;
    P.g.fast_retired++;''', '''    p->fast = VK_NULL_HANDLE;
    for (unsigned i = 0; i < 4; ++i) library_release(p->fast_libraries[i]);
    memset(p->fast_libraries, 0, sizeof p->fast_libraries);
    P.g.fast_retired++;''')
    text = replace(text, 'static void idle_compute_register(void *unused) {',
                   'static unsigned idle_library_reclaim(void *, const RcAdmissionVector *);\n\n'
                   'static void idle_compute_register(void *unused) {')
    text = replace(text, '        rt_fatal("vk_pipeline: cannot register graphics pipeline reclamation");',
                   '''        rt_fatal("vk_pipeline: cannot register graphics pipeline reclamation");
    if (resource_core_budget_register_idle_reclaimer(RC_BUDGET_PIPELINE, domains, idle_library_reclaim, NULL)
            != RC_ADMISSION_OK)
        rt_fatal("vk_pipeline: cannot register stage library reclamation");''')
    text = replace(text, '''// (a monolithic build with the same modules), which replaces the fast one in the Pipe when done. Libraries and fast
// pipelines live until vk_pipeline_shutdown.''', '''// (a monolithic build with the same modules), which replaces the fast one in the Pipe when done.
// A linked handle holds its libraries until the last recording part releases that handle.''')
    text = replace(text, '''typedef struct Lib { struct Lib *next; uint64_t hash; VkPipeline pipe; uint32_t size; uint8_t pre, used, building, pad;
                     struct LibJob *job; uint8_t key[]; } Lib;
// pre: built by the boot prebuild ("stage library prebuild" below); used: a draw's link found it; building: a thread
// builds it or job holds it queued (pipe not set yet); entries live until libs_destroy
static Lib *libs[LIB_BUCKETS];''', '''typedef struct Lib {
    struct Lib *next, *idle_next, **idle_link;
    uint64_t hash;
    VkPipeline pipe;
    uint32_t size, borrowers;
    uint8_t pre, used, building, evicted;
    struct LibJob *job;
    uint8_t key[];
} Lib;
static Lib *libs[LIB_BUCKETS], *idle_libraries;

static void library_idle_remove(Lib *b) {
    if (!b->idle_link) return;
    *b->idle_link = b->idle_next;
    if (b->idle_next) b->idle_next->idle_link = b->idle_link;
    b->idle_next = NULL;
    b->idle_link = NULL;
}

static void library_idle_add(Lib *b) {
    if (!b->pipe || b->building || b->borrowers || b->idle_link) return;
    b->idle_next = idle_libraries;
    b->idle_link = &idle_libraries;
    if (idle_libraries) idle_libraries->idle_link = &b->idle_next;
    idle_libraries = b;
}

static Lib *library_retain(Lib *b) {
    if (!b) return NULL;
    if (b->borrowers == UINT32_MAX) rt_fatal("vk_pipeline: stage library use count exhausted");
    library_idle_remove(b);
    b->borrowers++;
    return b;
}

static void library_release(Lib *b) {
    if (!b) return;
    if (!b->borrowers) rt_fatal("vk_pipeline: stage library released twice");
    --b->borrowers;
    library_idle_add(b);
}

static unsigned idle_library_reclaim(void *unused, const RcAdmissionVector *deficit) {
    (void)unused;
    (void)deficit;
    if (!plat_mutex_trylock(&idle_compute_reclaim_lock)) return RC_BUDGET_RECLAIM_BUSY;
    if (!plat_mutex_trylock(&P.lock)) {
        plat_mutex_unlock(&idle_compute_reclaim_lock);
        return RC_BUDGET_RECLAIM_BUSY;
    }
    VkPipeline retired[8];
    unsigned count = 0;
    const VkDevice device = P.device;
    if (P.ready && !__atomic_load_n(&pipe_budget_stopping, __ATOMIC_ACQUIRE)) {
        while (idle_libraries && count < sizeof retired / sizeof retired[0]) {
            Lib *b = idle_libraries;
            if (b->borrowers || b->building || !b->pipe) rt_fatal("vk_pipeline: invalid idle stage library");
            library_idle_remove(b);
            retired[count++] = b->pipe;
            b->pipe = VK_NULL_HANDLE;
            b->evicted = 1;
        }
    }
    plat_mutex_unlock(&P.lock);
    for (unsigned i = 0; i < count; ++i) vkDestroyPipeline(device, retired[i], NULL);
    plat_mutex_unlock(&idle_compute_reclaim_lock);
    return count ? RC_BUDGET_RECLAIM_DESTROYED : RC_BUDGET_RECLAIM_NONE;
}''')
    text = replace(text, '''    if (b) {
        if (pipe) vkDestroyPipeline(P.device, pipe, NULL);
        return b->pipe;
    }
    if (!(b = calloc(1, sizeof *b + size))) return pipe;''', '''    if (b) {
        if (b->evicted && pipe) {
            b->pipe = pipe;
            b->evicted = 0;
            library_idle_add(b);
        } else if (pipe) vkDestroyPipeline(P.device, pipe, NULL);
        return b->pipe;
    }
    if (!(b = calloc(1, sizeof *b + size))) {
        if (pipe) vkDestroyPipeline(P.device, pipe, NULL);
        return VK_NULL_HANDLE;
    }''')
    text = replace(text, '''    libs[h % LIB_BUCKETS] = b;
    return pipe;
}''', '''    libs[h % LIB_BUCKETS] = b;
    library_idle_add(b);
    return pipe;
}''')
    text = replace(text, '''typedef struct LibJob { struct LibJob *next; Lib *b; int kind; Layout *l; VkPipeState s; GKey k; Pipe *p; } LibJob;''',
        '''typedef struct LibJob { struct LibJob *next; Lib *b, *borrowed[2]; int kind; Layout *l;
                        VkPipeState s; GKey k; Pipe *p; } LibJob;''')
    text = replace(text, '    b->pipe = pipe, b->building = 0;', '''    b->pipe = pipe, b->building = 0;
    if (pipe) b->evicted = 0;
    library_idle_add(b);''')
    start = text.index('static VkPipeline lib_get(')
    stop = text.index('static void libs_destroy(', start)
    text = text[:start] + '''static Lib *lib_get(int kind, const VkPipeState *s, const GKey *k, Layout *l, const void *key, uint32_t size,
                    int build, int *miss) {
    const uint64_t h = key_hash(key, size);
    Lib *b = lib_find(h, key, size);
    while (b && b->building) {
        if (!build) {
            *miss = 1;
            return NULL;
        }
        if (b->job) U.stolen++, lib_steal(b);
        else plat_cond_wait(&done_cv, &P.lock);
    }
    if (b && !b->evicted) {
        if (b->pre && !b->used) b->used = 1, P.g.pre_used[kind]++;
        return b->pipe ? library_retain(b) : NULL;
    }
    if (!build || ((kind == LIB_PR || kind == LIB_FS) && !half_layout(l, kind == LIB_FS))) {
        *miss = 1;
        return NULL;
    }
    if (!b) b = lib_new(h, key, size);
    if (!b) return NULL;
    b->building = 1;
    return lib_build(b, kind, s, k, l) ? library_retain(b) : NULL;
}

''' + text[stop:]
    text = replace(text, 'static void libs_destroy(void) {', 'static void libs_destroy(void) {\n    idle_libraries = NULL;')
    text = replace(text, '''static VkPipeline gpl_link(const VkPipeState *s, const GKey *k, const Layout *lc, int build, int *final) {''',
        '''static void graphics_link_drop(VkPipeline pipe, Lib *const retained[4]) {
    if (pipe) vkDestroyPipeline(P.device, pipe, NULL);
    for (unsigned i = 0; i < 4; ++i) library_release(retained[i]);
}

static VkPipeline gpl_link(const VkPipeState *s, const GKey *k, const Layout *lc, int build, int *final,
                           Lib *retained[4]) {
    memset(retained, 0, 4 * sizeof *retained);''')
    text = replace(text, '''    VkPipeline lib[4];
    lib[1] = lib_get(LIB_PR, s, k, l, &pk, sizeof pk, build, &miss);   // shader libraries first: no work when absent
    lib[2] = miss ? VK_NULL_HANDLE : lib_get(LIB_FS, s, k, l, &fk, sizeof fk, build, &miss);
    if (miss) {
        if (!build) *final = 0, P.g.defer++;
        return VK_NULL_HANDLE;
    }
    lib[0] = lib_get(LIB_VI, s, k, l, &vk_, sizeof vk_, 1, &miss);
    lib[3] = lib_get(LIB_FO, s, k, l, &ok, sizeof ok, 1, &miss);
    VkPipeline pipe = VK_NULL_HANDLE;
    if (lib[0] && lib[1] && lib[2] && lib[3]) {''', '''    retained[1] = lib_get(LIB_PR, s, k, l, &pk, sizeof pk, build, &miss);
    retained[2] = miss ? NULL : lib_get(LIB_FS, s, k, l, &fk, sizeof fk, build, &miss);
    if (miss) {
        if (!build) *final = 0, P.g.defer++;
        graphics_link_drop(VK_NULL_HANDLE, retained);
        return VK_NULL_HANDLE;
    }
    retained[0] = lib_get(LIB_VI, s, k, l, &vk_, sizeof vk_, 1, &miss);
    retained[3] = lib_get(LIB_FO, s, k, l, &ok, sizeof ok, 1, &miss);
    VkPipeline pipe = VK_NULL_HANDLE;
    if (retained[0] && retained[1] && retained[2] && retained[3]) {
        VkPipeline lib[4];
        for (unsigned i = 0; i < 4; ++i) lib[i] = retained[i]->pipe;''')
    text = replace(text, '''        // Libraries/layouts are stable until shutdown. Release even for a drawing-thread fast link so required
        // admission cannot wait under the shared registry lock; callers already resolve a competing publication.''',
        '''        // Borrow each library across driver creation and transfer the references to the published handle.
        // Admission can release other idle libraries while this link runs.''')
    text = replace(text, '    if (pipe) P.g.links++, P.g.fb_links += k->fbl != 0;',
        '''    if (!pipe) graphics_link_drop(VK_NULL_HANDLE, retained);
    if (pipe) P.g.links++, P.g.fb_links += k->fbl != 0;''')
    text, changes = re.subn(r'(?m)^( +)(VkPipeline f = .*?gpl_link\([^\n]*), &final\);', r'\1Lib *retained[4];\n\1\2, &final, retained);', text)
    assert changes == 4
    text = text.replace('graphics_fast_publish(p, f)', 'graphics_fast_publish(p, f, retained)')
    text = replace(text, 'graphics_fast_publish(j->p, f)', 'graphics_fast_publish(j->p, f, retained)')
    text = text.replace('vkDestroyPipeline(P.device, f, NULL);', 'graphics_link_drop(f, retained);')
    text = replace(text, '''    U.running--;
    free(lj);''', '''    library_release(lj->borrowed[0]);
    library_release(lj->borrowed[1]);
    U.running--;
    free(lj);''')
    text = replace(text, '''        if ((b[i] = lib_find(h, key[i], size[i]))) continue;
        if (!half_layout(l, i)) return 0;   // gpl_link reports it
        LibJob *j = calloc(1, sizeof *j);
        if (!j || !(b[i] = lib_new(h, key[i], size[i]))) {''', '''        b[i] = lib_find(h, key[i], size[i]);
        if (b[i] && (b[i]->building || !b[i]->evicted)) continue;
        if (!half_layout(l, i)) return 0;
        LibJob *j = calloc(1, sizeof *j);
        if (!j || (!b[i] && !(b[i] = lib_new(h, key[i], size[i])))) {''')
    text = replace(text, '        b[i]->job = j;', '        b[i]->job = j;\n        b[i]->building = 1;')
    text = replace(text, '''    *j = (LibJob){.l = l, .s = *s, .k = *k, .p = p};''',
        '''    *j = (LibJob){.l = l, .s = *s, .k = *k, .p = p,
                  .borrowed = {library_retain(b[0]), library_retain(b[1])}};''')
    start = text.index('static void lib_wait(')
    stop = text.index('// ---- stage libraries ahead', start)
    wait = text[start:stop]
    wait = wait.replace('    double steal_at', '    library_retain(b[0]);\n    library_retain(b[1]);\n    double steal_at')
    wait = wait.replace('if (!b[0]->building && !b[1]->building) return;', 'if (!b[0]->building && !b[1]->building) break;')
    wait = wait.replace('            return;', '            break;')
    wait = wait.rstrip().removesuffix('}') + '    library_release(b[0]);\n    library_release(b[1]);\n}\n\n'
    return text[:start] + wait + text[stop:]
