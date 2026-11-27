// The narrow diagnostic observes the two real depth resources selected by the original Field copies.
static int placed_cut_subject(const VkNativeImageHold *hold) {
    const VkImagePlane *plane = &hold->plane;
    const VkNativePlacement *p = &hold->fact.placement;
    if (!hold->pool_placement || !plane->owner.id || plane->recipe.format != VK_FORMAT_D32_SFLOAT ||
        !rt_knob("PLACED_CUT_WATCH", "0")) return 0;
    if (plane->recipe.width == 2580 && plane->recipe.height == 1080 && p->offset == 0) return 1;
    if (plane->recipe.width == 1290 && plane->recipe.height == 540 && p->offset == 57119744) return 2;
    return 0;
}

static void placed_cut_lifecycle(const VkNativeImageHold *hold, const VkNativeImageHold *actor,
        const char *event, RcRegistryPosition original, uint64_t part) {
    const unsigned subject = placed_cut_subject(hold);
    if (!subject) return;
    const VkImagePlane *plane = &hold->plane;
    const VkNativePlacement *p = &hold->fact.placement;
    const VkNativePlacement *a = actor ? &actor->fact.placement : NULL;
    const unsigned destructive = actor || strstr(event, "failed") || strstr(event, "discard") || strstr(event, "revoke");
    if (destructive && !rc_registry_position_valid(plane->output) && !actor) return;
    static unsigned events[2][2];
    if (events[subject - 1][destructive]++ >= (destructive ? 40 : 24)) return;
    rt_log("resource-core placed-cut lifecycle event=%s subject=%u owner=%llu birth=%llu image=%p memory=%p "
           "offset=%llu bytes=%llu mapping=%llu backing=%llu at_scene=%llu at_ordinal=%llu part=%llu "
           "saved_scene=%llu saved_ordinal=%llu saved_part=%llu layout_scene=%llu layout_ordinal=%llu "
           "actor_birth=%llu actor_image=%p actor_memory=%p actor_offset=%llu actor_bytes=%llu",
           event, subject, (unsigned long long)plane->owner.id, (unsigned long long)plane->birth,
           (void *)hold->image, (void *)p->memory, (unsigned long long)p->offset, (unsigned long long)p->size,
           (unsigned long long)plane->interval.mapping, (unsigned long long)plane->interval.range.backing,
           (unsigned long long)original.scene, (unsigned long long)original.ordinal, (unsigned long long)part,
           (unsigned long long)plane->output.scene, (unsigned long long)plane->output.ordinal,
           (unsigned long long)plane->batch, (unsigned long long)hold->placed_layout.at.initialized.scene,
           (unsigned long long)hold->placed_layout.at.initialized.ordinal,
           (unsigned long long)(actor ? actor->fact.generation : 0), actor ? (void *)actor->image : NULL,
           a ? (void *)a->memory : NULL, (unsigned long long)(a ? a->offset : 0),
           (unsigned long long)(a ? a->size : 0));
}
