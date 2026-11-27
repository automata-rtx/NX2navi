static void native_rmw_word_release(void *opaque) {
    VkMemNativeRmwWord *word = opaque;
    if (__atomic_fetch_sub(&word->references, 1, __ATOMIC_ACQ_REL) == 1)
        native_rmw_word_destroy(word);
}
static void native_rmw_word_binding_canceled(void *opaque, int may_have_executed) {
    (void)may_have_executed;
    native_rmw_word_release(opaque);
}
static void native_rmw_word_record_physical(VkMemNativeRmwWord *word) {
    if (word->physical_recorded) return;
    word->physical_recorded = 1;
    __atomic_fetch_add(&word->references, 1, __ATOMIC_RELAXED);
    // A barrier or descriptor can expose native memory before the draw. Keep that owner separately.
    vk_completion_add_owned(word->source.read.scene, native_rmw_word_release, native_rmw_word_binding_canceled, word);
}
int vk_mem_native_rmw_word_bind(VkMemNativeRmwWord *word, VkCommandBuffer body) {
    if (!word || !body || word->body || !word->tickets[0].id || !word->tickets[1].id) return 0;
    if (word->bound) return word->bound == body;
    word->bound = body;
    native_rmw_word_record_physical(word);
    return 1;
}
static void native_rmw_word_cancel_tickets(VkMemNativeRmwWord *word, int possibly_executed) {
    RcRegistry *registry = rc_registry_runtime();
    for (unsigned i = 0; i < 2; ++i) {
        if (!word->tickets[i].id) continue;
        if (rc_registry_write_abandon(registry, word->tickets[i], possibly_executed) != RC_REGISTRY_OK)
            rc_registry_fail_closed(registry);
        word->tickets[i] = (RcRegistryWrite){0};
    }
}
void vk_mem_native_rmw_word_cancel(VkMemNativeRmwWord **owned) {
    if (!owned || !*owned) return;
    VkMemNativeRmwWord *word = *owned;
    *owned = NULL;
    native_rmw_word_cancel_tickets(word, 0);
    native_rmw_word_release(word);
}
static void native_rmw_word_cancel_submitted(void *opaque, int possibly_executed) {
    VkMemNativeRmwWord *word = opaque;
    // A native prefix may have been handed even when the enclosing scene tail was canceled.
    possibly_executed |= rc_registry_position_handed(rc_registry_runtime(), word->output);
    native_rmw_word_cancel_tickets(word, possibly_executed);
    native_rmw_word_release(word);
}
void vk_mem_native_rmw_word_issued(VkMemNativeRmwWord **owned, VkCommandBuffer body) {
    VkMemNativeRmwWord *word = owned ? *owned : NULL;
    if (!word || !body || (!RW.scene && !word->workspace) || RW.word_count == RMW_WORD_LIMIT ||
        word->bound != body || word->body || !word->tickets[0].id || !word->tickets[1].id)
        rt_fatal("vk: issued native mesh RMW lost its exact receipt");
    *owned = NULL;
    word->body = body;
    if (!RW.scene) RW.workspace = word->workspace;
    word->next = RW.scene;
    RW.scene = word;
    RW.word_count++;
    RcRegistry *registry = rc_registry_runtime();
    if (rc_registry_buffer_access_record(registry, word->tickets[0], word->source.native, word->output) != RC_REGISTRY_OK ||
        rc_registry_buffer_access_record(registry, word->tickets[1], word->source.native, word->output) != RC_REGISTRY_OK)
        rc_registry_fail_closed(registry);
    vk_completion_add_owned(word->output.scene, native_rmw_word_completed, native_rmw_word_cancel_submitted, word);
}
