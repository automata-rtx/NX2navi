static Pipe *fixture_pipe;
static VkPipeState fixture_state;
static unsigned fixture_phase, fixture_acquired;

void focused_graphics_begin(unsigned phase) { fixture_phase = phase + 1; }

static void focused_graphics_selected(Pipe *p, const VkPipeState *s, VkPipeline handle, VkPipelineUse **use) {
    if (!fixture_phase || !handle || !use || !*use) return;
    if ((*use)->which != PIPE_USE_FINAL || (fixture_pipe && fixture_pipe != p))
        rt_fatal("focused graphics: expected the same monolithic metadata in both original draws");
    fixture_pipe = p;
    fixture_state = *s;
    ++fixture_acquired;
}

void focused_graphics_held(void) {
    plat_mutex_lock(&P.lock);
    Pipe *p = fixture_pipe;
    const VkPipeline held = p ? p->info.pipeline : VK_NULL_HANDLE;
    if (!held || p->final_uses != 1 || p->idle_link || fixture_acquired != 1)
        rt_fatal("focused graphics: earlier handed draw must keep exactly one recording lease");
    plat_mutex_unlock(&P.lock);
    idle_graphics_reclaim(NULL, NULL);
    plat_mutex_lock(&P.lock);
    if (p->info.pipeline != held || p->graphics_evicted)
        rt_fatal("focused graphics: pressure reclaimed a handle from a pending draw");
    plat_mutex_unlock(&P.lock);
}

void focused_graphics_retired(unsigned phase) {
    fixture_phase = 0;
    plat_mutex_lock(&P.lock);
    Pipe *p = fixture_pipe;
    if (!p || p->final_uses || !p->info.pipeline || !p->idle_link || fixture_acquired != phase + 1)
        rt_fatal("focused graphics: fence did not release the selected final handle");
    plat_mutex_unlock(&P.lock);
    if (!(idle_graphics_reclaim(NULL, NULL) & RC_BUDGET_RECLAIM_DESTROYED))
        rt_fatal("focused graphics: no completed final handle was reclaimed");
    plat_mutex_lock(&P.lock);
    if (!p->graphics_evicted || p->info.pipeline)
        rt_fatal("focused graphics: reclaim must retain metadata and evict only the native handle");
    plat_mutex_unlock(&P.lock);
}

void focused_graphics_libraries(void) {
    GKey key;
    gkey_fill(&fixture_state, &key);
    int final = 0;
    Lib *libs[4];
    plat_mutex_lock(&P.lock);
    const VkPipeline linked = gpl_link(&fixture_state, &key, fixture_pipe->lay, 1, &final, libs);
    if (!linked) rt_fatal("focused graphics: could not make a real dependent linked pipeline");
    plat_mutex_unlock(&P.lock);
    idle_library_reclaim(NULL, NULL);
    plat_mutex_lock(&P.lock);
    for (unsigned i = 0; i < 4; ++i)
        if (!libs[i]->pipe || libs[i]->borrowers != 1 || libs[i]->idle_link)
            rt_fatal("focused graphics: live native link failed to retain its libraries");
    graphics_link_drop(linked, libs);
    plat_mutex_unlock(&P.lock);
    if (!(idle_library_reclaim(NULL, NULL) & RC_BUDGET_RECLAIM_DESTROYED))
        rt_fatal("focused graphics: released native libraries did not evict");
    plat_mutex_lock(&P.lock);
    for (unsigned i = 0; i < 4; ++i)
        if (libs[i]->pipe || libs[i]->borrowers || !libs[i]->evicted)
            rt_fatal("focused graphics: an unborrowed native library remained resident");
    Lib *again[4];
    const VkPipeline rebuilt = gpl_link(&fixture_state, &key, fixture_pipe->lay, 1, &final, again);
    if (!rebuilt) rt_fatal("focused graphics: a later link could not rebuild its libraries");
    for (unsigned i = 0; i < 4; ++i)
        if (again[i] != libs[i] || !again[i]->pipe)
            rt_fatal("focused graphics: a library rebuild changed its metadata identity");
    graphics_link_drop(rebuilt, again);
    plat_mutex_unlock(&P.lock);
}
