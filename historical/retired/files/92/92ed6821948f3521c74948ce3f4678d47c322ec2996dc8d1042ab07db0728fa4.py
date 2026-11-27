"""Keep graphics recipe identity stable while reclaiming idle native handles."""


def header(text, replace):
    return replace(text, 'typedef struct Pipe VkPipelineUse;', 'typedef struct VkPipelineUse VkPipelineUse;')


def pipeline(text, replace):
    text = replace(text, 'typedef struct Pipe {', '''enum { PIPE_USE_COMPUTE, PIPE_USE_FAST, PIPE_USE_FINAL };
struct VkPipelineUse { struct Pipe *owner; unsigned which; };

typedef struct Pipe {''')
    text = replace(text, '''    VkPipeline fast_identity;        // published once, including after the fast handle is freed
    uint32_t fast_uses;
    uint8_t fast_pinned;''', '''    VkPipelineUse fast_use, final_use, compute_use;
    uint32_t fast_uses, final_uses, graphics_fs_off;
    uint8_t fast_pinned, final_pinned, graphics_evicted;''')
    text = replace(text, 'static Pipe *idle_compute;', 'static Pipe *idle_compute, *idle_graphics;')
    text = replace(text, '    p->hash = h, p->key_size = size;', '''    p->hash = h, p->key_size = size;
    p->fast_use = (VkPipelineUse){p, PIPE_USE_FAST};
    p->final_use = (VkPipelineUse){p, PIPE_USE_FINAL};
    p->compute_use = (VkPipelineUse){p, PIPE_USE_COMPUTE};''')
    text = replace(text, '    __atomic_store_n(&p->fast_identity, pipe, __ATOMIC_RELEASE);\n', '')
    start = text.index('static void graphics_fast_claim(')
    end = text.index('static void idle_compute_publish(', start)
    text = text[:start] + '''// Reclaimable entries have a native handle and no live user. Each Pipe belongs to one idle list at a time.
static void idle_pipeline_push(Pipe **head, Pipe *pipe) {
    if (pipe->idle_link) return;
    pipe->idle_next = *head;
    pipe->idle_link = head;
    if (*head) (*head)->idle_link = &pipe->idle_next;
    *head = pipe;
}

static void idle_compute_push(Pipe *pipe) { idle_pipeline_push(&idle_compute, pipe); }
static void idle_compute_adopt(Pipe *pipe);

static void graphics_cache_idle(Pipe *p) {
    if (p && !p->building && !p->link_queued && p->info.pipeline && p->info.pipeline != p->fast &&
        !p->final_uses && !p->final_pinned)
        idle_pipeline_push(&idle_graphics, p);
}

static void graphics_claim(Pipe *p, VkPipeline pipeline, VkPipelineUse **use) {
    if (!p || !pipeline) return;
    const int fast = p->fast == pipeline;
    if (!fast) idle_compute_adopt(p);
    if (!use) {
        // A raw caller may retain the native handle across recording parts.
        if (fast) p->fast_pinned = 1;
        else p->final_pinned = 1;
        return;
    }
    uint32_t *count = fast ? &p->fast_uses : &p->final_uses;
    if (*count == UINT32_MAX) rt_fatal("vk_pipeline: graphics use count exhausted");
    ++*count;
    *use = fast ? &p->fast_use : &p->final_use;
}

''' + text[end:]
    anchor = 'static void idle_compute_register(void *unused) {'
    text = replace(text, anchor, '''static unsigned idle_graphics_reclaim(void *unused, const RcAdmissionVector *deficit) {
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
        while (idle_graphics && count < sizeof retired / sizeof retired[0]) {
            Pipe *p = idle_graphics;
            if (p->building || p->link_queued || p->final_pinned || p->final_uses ||
                !p->info.pipeline || p->info.pipeline == p->fast)
                rt_fatal("vk_pipeline: invalid idle graphics pipeline");
            idle_compute_adopt(p);
            retired[count++] = p->info.pipeline;
            __atomic_store_n(&p->info.pipeline, VK_NULL_HANDLE, __ATOMIC_RELEASE);
            p->graphics_evicted = 1;
        }
    }
    plat_mutex_unlock(&P.lock);
    for (unsigned i = 0; i < count; ++i) vkDestroyPipeline(device, retired[i], NULL);
    plat_mutex_unlock(&idle_compute_reclaim_lock);
    return count ? RC_BUDGET_RECLAIM_DESTROYED : RC_BUDGET_RECLAIM_NONE;
}

''' + anchor)
    text = replace(text, '        rt_fatal("vk_pipeline: cannot register dormant compute pipeline reclamation");',
        '''        rt_fatal("vk_pipeline: cannot register dormant compute pipeline reclamation");
    if (resource_core_budget_register_idle_reclaimer(RC_BUDGET_PIPELINE, domains, idle_graphics_reclaim, NULL)
            != RC_ADMISSION_OK)
        rt_fatal("vk_pipeline: cannot register graphics pipeline reclamation");''')
    text = replace(text, '''        p->link_queued = 0;
        U.links++;''', '''        p->link_queued = 0;
        graphics_cache_idle(p);
        U.links++;''')
    for indent in ('    ', '        '):
        text = replace(text, indent + 'j->p->job = NULL;\n' + indent + 'if (pipe) {',
            indent + 'j->p->job = NULL;\n' + indent + 'graphics_cache_idle(j->p);\n' + indent + 'if (pipe) {')
    text = replace(text, '''    if (!j || !p) {
        free(j);''', '''    if (p) p->graphics_fs_off = span - 1;
    if (!j || !p) {
        graphics_cache_idle(p);
        free(j);''')
    text = replace(text, '''    if (p) {
        if (!p->building) P.stats.hits++;
    } else {
        p = pipe_miss(s, &k, h, async, &queued);
    }''', '''    if (p && p->graphics_evicted) {
        while (p->building) plat_cond_wait(&done_cv, &P.lock);
        if (p->graphics_evicted) {
            p->building = 1;
            plat_mutex_unlock(&P.lock);
            VkPipeline restored = create_graphics(s, &k, p->lay, p->graphics_fs_off);
            plat_mutex_lock(&P.lock);
            p->building = 0;
            if (restored) {
                p->graphics_evicted = 0;
                __atomic_store_n(&p->info.pipeline, restored, __ATOMIC_RELEASE);
                P.stats.graphics++;
            }
            plat_cond_broadcast(&done_cv);
        }
    } else if (p) {
        if (!p->building) P.stats.hits++;
    } else {
        p = pipe_miss(s, &k, h, async, &queued);
    }''')
    text = text.replace('    graphics_fast_claim(p, pipe, use);', '    graphics_claim(p, pipe, use);')
    text = replace(text, '''    *use = NULL;
    Pipe *p = (Pipe *)((char *)info - offsetof(Pipe, info));
    VkPipeline pipe = __atomic_load_n(&info->pipeline, __ATOMIC_ACQUIRE);
    // Optimized handles remain resident, so their steady-state memo hits need no mutex or lease.
    if (!pipe || pipe != __atomic_load_n(&p->fast_identity, __ATOMIC_ACQUIRE)) return pipe;
    plat_mutex_lock(&P.lock);
    pipe = info->pipeline;''', '''    if (use) *use = NULL;
    Pipe *p = (Pipe *)((char *)info - offsetof(Pipe, info));
    plat_mutex_lock(&P.lock);
    VkPipeline pipe = info->pipeline;''')
    text = replace(text, '''            *use = p;
        } else p->compute_pinned''', '''            *use = &p->compute_use;
        } else p->compute_pinned''')
    text = replace(text, '''    uint32_t *count = use->info.bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS ? &use->fast_uses : &use->compute_uses;''',
        '''    Pipe *p = use->owner;
    uint32_t *count = use->which == PIPE_USE_FAST ? &p->fast_uses :
        use->which == PIPE_USE_FINAL ? &p->final_uses : &p->compute_uses;''')
    text = replace(text, '''        if (use->info.bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
            if (!use->fast_uses) rt_fatal("vk_pipeline: graphics use released twice");
            if (!--use->fast_uses) idle = graphics_fast_retire(use);
        } else {
            if (!use->compute_uses) rt_fatal("vk_pipeline: compute use released twice");
            idle = !--use->compute_uses && !use->compute_pinned;
            if (idle) idle_compute_push(use);
        }''', '''        Pipe *p = use->owner;
        if (use->which == PIPE_USE_FAST) {
            if (!p->fast_uses) rt_fatal("vk_pipeline: graphics fast use released twice");
            if (!--p->fast_uses) idle = graphics_fast_retire(p);
        } else if (use->which == PIPE_USE_FINAL) {
            if (!p->final_uses) rt_fatal("vk_pipeline: graphics final use released twice");
            if (!--p->final_uses) {
                graphics_cache_idle(p);
                idle = p->idle_link != NULL;
            }
        } else {
            if (!p->compute_uses) rt_fatal("vk_pipeline: compute use released twice");
            idle = !--p->compute_uses && !p->compute_pinned;
            if (idle) idle_compute_push(p);
        }''')
    return replace(text, '    idle_compute = NULL;', '    idle_compute = idle_graphics = NULL;')


def draw(text, replace):
    text = replace(text, '''    if (pipe_memo_on() && cx->PM.valid && !memcmp(&cx->PM.s, &s, sizeof s)) {
        info = cx->PM.info, pending = 0;
        p = vk_pipeline_graphics_memo_acquire(info, &fast_use);''',
        '''    if (pipe_memo_on() && cx->PM.valid && !memcmp(&cx->PM.s, &s, sizeof s) &&
        (p = vk_pipeline_graphics_memo_acquire(cx->PM.info, &fast_use))) {
        info = cx->PM.info, pending = 0;''')
    return replace(text, '''        pipe = __atomic_load_n(&info->pipeline, __ATOMIC_ACQUIRE);   // its optimised build once swapped in
        if (!pipe) return;''', '''        pipe = vk_pipeline_graphics_memo_acquire(info, NULL);
        if (!pipe) {
            pmemo[pi].used = 0;
            pipe = vk_pipeline_graphics_async(&ms, &info, &pending, 0);
            if (pending || !pipe || !info) return;
            pmemo[pi].p = pipe, pmemo[pi].info = info, pmemo[pi].used = 1;
        }''')
