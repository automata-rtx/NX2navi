typedef struct {
    uint64_t birth, actor_birth, version, prior_part, part, command;
    RcRegistryPosition at, prior, established;
    VkImage actor_image;
    VkNativePlacement actor;
    const char *cause;
} PlacedCutEvent;

static PlacedCutEvent placed_cut_latest[2];

static void placed_cut_remember(const VkNativeImageHold *hold, const VkNativeImageHold *actor,
        const char *event, RcRegistryPosition original, uint64_t part) {
    const unsigned subject = placed_cut_subject(hold);
    if (!subject) return;
    const VkImagePlane *plane = &hold->plane;
    PlacedCutEvent *last = &placed_cut_latest[subject - 1];
    RcRegistryNativeAttachment prior = {0};
    const RcRegistryImageBinding binding = {(uint64_t)(uintptr_t)hold->image, plane->owner};
    const int had_version = rc_registry_placed_image_version(rc_registry_runtime(), binding, plane->birth,
        (RcRegistryPosition){UINT64_MAX, UINT64_MAX}, &prior);
    // A metadata-only revoke can precede the actual version clear. Preserve the latter when the exact
    // registry lookup still found its old value, even if the compatibility plane's output was already zero.
    if (!had_version && last->birth == plane->birth && last->version) return;
    *last = (PlacedCutEvent){.birth = plane->birth, .actor_birth = actor ? actor->fact.generation : 0,
        .version = had_version ? prior.version : 0, .prior_part = had_version ? prior.recording.part : plane->batch,
        .part = part, .command = vk_exec_recording_command(), .at = original,
        .prior = had_version ? prior.output : plane->output, .established = hold->placed_layout.at.initialized,
        .actor_image = actor ? actor->image : VK_NULL_HANDLE,
        .actor = actor ? actor->fact.placement : (VkNativePlacement){0}, .cause = event};
}

static void placed_cut_at_read(const VkNativeImageHold *hold, RcRegistryPosition at, int retained) {
    const unsigned subject = placed_cut_subject(hold);
    if (!subject || retained || frame_step_world_us() < 0) return;
    static unsigned observations[2];
    if (observations[subject - 1]++ >= 4) return;
    const PlacedCutEvent *last = &placed_cut_latest[subject - 1];
    const VkImagePlane *plane = &hold->plane;
    const VkNativePlacement *p = &hold->fact.placement;
    if (last->birth != plane->birth) return;
    rt_log("resource-core placed-cut last-change subject=%u cause=%s owner=%llu birth=%llu image=%p "
        "memory=%p offset=%llu bytes=%llu mapping=%llu backing=%llu read_scene=%llu read_ordinal=%llu "
        "at_scene=%llu at_ordinal=%llu command=%#llx part=%llu version=%llu prior_scene=%llu prior_ordinal=%llu prior_part=%llu "
        "layout_scene=%llu layout_ordinal=%llu actor_birth=%llu actor_image=%p actor_memory=%p actor_offset=%llu actor_bytes=%llu",
        subject, last->cause, (unsigned long long)plane->owner.id, (unsigned long long)plane->birth,
        (void *)hold->image, (void *)p->memory, (unsigned long long)p->offset, (unsigned long long)p->size,
        (unsigned long long)plane->interval.mapping, (unsigned long long)plane->interval.range.backing,
        (unsigned long long)at.scene, (unsigned long long)at.ordinal, (unsigned long long)last->at.scene,
        (unsigned long long)last->at.ordinal, (unsigned long long)last->command, (unsigned long long)last->part,
        (unsigned long long)last->version,
        (unsigned long long)last->prior.scene, (unsigned long long)last->prior.ordinal, (unsigned long long)last->prior_part,
        (unsigned long long)last->established.scene, (unsigned long long)last->established.ordinal,
        (unsigned long long)last->actor_birth, (void *)last->actor_image, (void *)last->actor.memory,
        (unsigned long long)last->actor.offset, (unsigned long long)last->actor.size);
}
