int vk_native_placed_layout_current(VkNativeImageHold *hold, const VkTexImage *chosen, VkPlacedLayout *out) {
    native_image_lock();
    const int exact = placed_transfer_shape(hold, chosen) &&
        rc_registry_position_valid(hold->placed_layout.at.initialized);
    if (exact) *out = hold->placed_layout;
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

int vk_native_placed_layout_issued(const VkImagePlaneWrite *write) {
    VkNativeImageHold *hold = write->native;
    if (!hold) return 0;
    native_image_lock();
    const RcRegistryNativeRecording recording = {write->batch, vk_exec_recording_command()};
    const int exact = hold->pool_placement && hold->plane.owner.id == write->plane.owner.id &&
        hold->plane.birth == write->plane.birth && recording.part && recording.command &&
        rc_registry_position_valid(write->output);
    if (exact) {
        // Publishing layout alone leaves the actual texel definedness unresolved.
        placed_overlap_written(hold, 1);
        hold->placed_layout = (VkPlacedLayout){.at = {write->output, recording}};
    }
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

int vk_native_placed_attachment_issued(const VkImagePlaneWrite *write, VkPlacedLayout established) {
    VkNativeImageHold *hold = write->native;
    if (!hold) return 0;
    native_image_lock();
    VkImagePlane *plane = &hold->plane;
    const VkPlacedLayout actual = hold->placed_layout;
    const RcRegistryNativeRecording recording = {write->batch, vk_exec_recording_command()};
    const int layout_order = rc_registry_position_compare(actual.at.initialized, write->output);
    const int same_recording = recording.part == actual.at.recording.part && recording.command == actual.at.recording.command;
    const int exact = hold->pool_placement && plane->owner.id == write->plane.owner.id &&
        plane->birth == write->plane.birth && recording.part && recording.command &&
        !rc_registry_position_compare(actual.at.initialized, established.at.initialized) &&
        actual.at.recording.part == established.at.recording.part &&
        actual.at.recording.command == established.at.recording.command &&
        (layout_order < 0 || (!layout_order && same_recording));
    int published = 0;
    if (exact) {
        RcRegistry *registry = rc_registry_runtime();
        const RcRegistryImageBinding binding = plane_binding(hold);
        const int same_output = !rc_registry_position_compare(plane->output, write->output) && plane->batch == write->batch;
        if (rc_registry_placed_image_written(registry, binding, plane->interval, write->output, 0) &&
            (same_output || rc_registry_placed_attachment_advance(registry, binding, plane->birth, write->output, recording,
                                                           plane->initialization.initialized)) &&
            placed_plane_effect_locked(hold, write->output)) {
            placed_overlap_written(hold, 0);
            plane->output = write->output;
            plane->batch = write->batch;
            plane->completed = 0;
            published = 1;
            if (rt_knob("PLACED_IMAGE_TRACE", "0")) {
                static unsigned reports[2];
                const unsigned world = frame_step_world_us() >= 0;
                if (__atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) < 48)
                    rt_log("resource-core placed-image attachment-output world=%u birth=%llu owner=%llu image=%p "
                           "scene=%llu ordinal=%llu part=%llu established_scene=%llu established_ordinal=%llu definedness=%s",
                           world, (unsigned long long)plane->birth, (unsigned long long)plane->owner.id, (void *)hold->image,
                           (unsigned long long)write->output.scene, (unsigned long long)write->output.ordinal,
                           (unsigned long long)write->batch, (unsigned long long)actual.at.initialized.scene,
                           (unsigned long long)actual.at.initialized.ordinal,
                           rc_registry_position_valid(plane->initialization.initialized) ? "candidate-initialized" : "opaque");
            }
        }
        if (!published) {
            rc_registry_native_attachment_discard(registry, binding);
            plane->output = (RcRegistryPosition){0};
        }
    }
    plat_rmutex_unlock(&cmd_lock);
    return published;
}

int vk_native_plane_opaque_copy_issued(const VkImagePlaneWrite *write) {
    VkNativeImageHold *hold = write->native;
    if (!hold) return 0;
    native_image_lock();
    const RcRegistryNativeRecording recording = {write->batch, vk_exec_recording_command()};
    const int exact = hold->plane.owner.id == write->plane.owner.id && hold->plane.birth == write->plane.birth;
    int recorded = 0;
    if (exact) {
        RcRegistry *registry = rc_registry_runtime();
        const RcRegistryImageBinding binding = plane_binding(hold);
        // A full layout seed can occur earlier during this same original copy. The absorbed seed is real,
        // but any region copied from an opaque current source revokes a whole-texel guarantee.
        RcRegistryNativeAttachment latest;
        if (rc_registry_native_attachment_read(registry, binding, hold->plane.birth,
                (RcRegistryPosition){write->output.scene, write->output.ordinal+1}, recording, &latest) &&
            !rc_registry_position_compare(latest.output, write->output)) rc_registry_native_attachment_discard(registry, binding);
        recorded = (!hold->pool_placement ||
            rc_registry_placed_image_written(registry, binding, hold->plane.interval, write->output, 0)) &&
            rc_registry_placed_attachment_advance(registry, binding, hold->plane.birth, write->output, recording,
                                                   (RcRegistryPosition){0});
        if (hold->pool_placement && recorded) {
            recorded = placed_plane_effect_locked(hold, write->output);
            if (recorded) {
                placed_overlap_written(hold, 0);
                hold->plane.output = write->output;
                hold->plane.batch = write->batch;
                hold->plane.completed = 0;
            }
        } else if (!hold->pool_placement) {
            if (rc_registry_position_valid(hold->plane.output)) native_plane_dependency_changed();
            hold->plane.output = (RcRegistryPosition){0};
            rc_registry_image_hold_unordered(registry, binding.image, &binding.hold, 1);
        }
        if (!recorded) rc_registry_native_attachment_discard(registry, binding);
        hold->plane.initialization = (RcRegistryNativeImageOrder){0};
    }
    plat_rmutex_unlock(&cmd_lock);
    return recorded;
}
