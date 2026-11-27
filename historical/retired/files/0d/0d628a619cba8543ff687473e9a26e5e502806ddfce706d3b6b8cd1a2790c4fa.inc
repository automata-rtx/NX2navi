static int exec_earlier_prefix(VkExec *ex, RcRegistryPosition through, uint64_t *point) {
    group_drain(ex, PW_SPLIT);
    if (vk_device_is_lost()) return 0;
    int has_commands = ex->recorded != part_start;
    if (has_commands) {
        const uint64_t pending = ex->resource_op;
        void *effect = vk_exec_effects_enter(NULL);
        ex->resource_op = 0;
        vk_exec_pass_end(ex);
        vk_exec_barrier(ex);
        ex->resource_op = pending;
        vk_exec_effects_leave(effect);
    }
    has_commands |= vk_exec_draw_prefix_host_barrier(ex);
    VkCommandBuffer tail = VK_NULL_HANDLE;
    const int ready = vk_sync_descriptor_prefix(ex->cb, &tail, through, has_commands, point);
    if (ready && tail) {
        vk_exec_draw_prefix_complete(ex);
        // These views came from begin-rendering in the retired prefix. The target still retains its image.
        ViewEnt *views = ex->views;
        for (int i = 0; i < ex->nviews; ++i) vkDestroyImageView(vk_ctx()->device, views[i].view, NULL);
        ex->nviews = 0;
    }
    if (tail) {
        ex->cb = tail;
        part_start = ex->recorded;
        part_t0 = kern_now_ns();
        split_draws = 0;
        ex->dirty = VK_EXEC_DIRTY_ALL;
        vk_exec_draw_new_cb();
        n_parts++;
    }
    return ready;
}

static void prefix_refusal(VkExec *ex, RcRegistryPosition read, const char *reason) {
    static uint32_t reported;
    if (reported >= 8 || !rt_knob("WRITER_PREFIX_TRACE", "0")) return;
    reported++;
    RcRegistry *registry = rc_registry_runtime();
    const RcRegistryStats stats = rc_registry_stats(registry);
    const RcRegistryPosition handed = rc_registry_handed_cutoff(registry);
    rt_log("resource-core writer-prefix refused reason=%s scene=%llu read=%llu op=%llu next=%llu worker=%d "
           "pending=%u writers=%u raw_pending=%llu handed_scene=%llu handed=%llu recorded=%llu part_start=%llu",
           reason, (unsigned long long)read.scene, (unsigned long long)read.ordinal,
           (unsigned long long)(ex ? ex->resource_op : 0), (unsigned long long)(ex ? ex->resource_next : 0),
           rw_chunk != NULL, stats.writer_pending, stats.writers,
           (unsigned long long)vk_completion_graphics_writes_pending(), (unsigned long long)handed.scene,
           (unsigned long long)handed.ordinal, (unsigned long long)(ex ? ex->recorded : 0),
           (unsigned long long)part_start);
}

int vk_exec_descriptor_prefix(VkExec *ex, RcRegistryPosition read, uint64_t *point) {
    *point = 0;
    if (!ex || x_cur != ex || rw_chunk || !ex->cb || !read.scene || read.scene != ex->fence ||
        !read.ordinal || read.ordinal != ex->resource_op * 2 || ex->resource_op != ex->resource_next) {
        prefix_refusal(ex, read, "recording-cut");
        return 0;
    }
    if (!vk_exec_effects_prefix_unrecorded()) {
        prefix_refusal(ex, read, "current-output");
        return 0;
    }
    if (!rc_registry_position_open(rc_registry_runtime(), read)) {
        prefix_refusal(ex, read, "registry-cut-closed");
        return 0;
    }
    if (exec_earlier_prefix(ex, (RcRegistryPosition){read.scene, read.ordinal - 1}, point)) return 1;
    prefix_refusal(ex, read, "queue-marker");
    return 0;
}

static void vk_exec_writer_prefix(VkExec *ex) {
    static uint64_t attempt_scene, attempt_ordinal;
    if (x_cur != ex || rw_chunk || !ex->cb || !ex->fence) return;
    // With live owners still unreclaimable, don't issue another queue wait on the same small run of operations.
    if (attempt_scene == ex->fence && ex->resource_next - attempt_ordinal < 128) return;
    attempt_scene = ex->fence;
    attempt_ordinal = ex->resource_next;
    const RcRegistryPosition through = {ex->fence, ex->resource_next * 2 + 1};
    if (!rc_registry_position_open(rc_registry_runtime(), through)) return;
    uint64_t point = 0;
    if (!exec_earlier_prefix(ex, through, &point)) prefix_refusal(ex, through, "writer-queue-marker");
}
