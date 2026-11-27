void vk_regular_snapshot_retain(void *owner) {
    __atomic_add_fetch(&((Arena *)owner)->refs, 1, __ATOMIC_RELAXED);
}

void vk_regular_snapshot_release(void *owner) {
    Arena *a = owner;
    if (!a || __atomic_sub_fetch(&a->refs, 1, __ATOMIC_ACQ_REL)) return;
    plat_mutex_lock(&free_lock);
    Arena **p = &active_arenas;
    while (*p && *p != a) p = &(*p)->active_next;
    if (!*p) rt_fatal("vk_usnap: released arena is missing its allocation owner");
    *p = a->active_next;
    a->fence = 0;
    a->next = free_arenas;
    free_arenas = a;
    plat_mutex_unlock(&free_lock);
}
