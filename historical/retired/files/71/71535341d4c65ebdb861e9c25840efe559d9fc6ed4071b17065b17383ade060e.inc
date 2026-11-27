// Native-only storage updates share the attachment ledger and recording part lifetime.
int vk_native_compute_storage_read(VkImage image, const VkNativeMapping *mapping, RcRegistryPosition read,
        RcRegistryNativeRecording recording, VkComputeStorageRead *out) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    const VkImagePlane *p = hold ? &hold->plane : NULL;
    RcRegistryNativeAttachment version;
    int ready = p && !hold->retired && p->owner.id && p->birth == hold->fact.generation &&
        vk_native_mapping_equal(mapping, &hold->fact.placement.original) &&
        ((!hold->pool_placement && vk_native_compute_storage_prepaid_format(p->recipe.format)) ||
            p->topology == vk_native_effect_topology()) && rc_registry_position_valid(hold->storage_output);
    if (ready) {
        ready = hold->pool_placement ? placed_plane_predecessor_locked(hold, read, recording, &version) :
            rc_registry_native_attachment_read(rc_registry_runtime(), plane_binding(hold), p->birth, read, recording, &version);
        ready = ready && !rc_registry_position_compare(version.output, hold->storage_output);
    }
    if (ready) *out = (VkComputeStorageRead){.plane=*p, .producer=version};
    plat_rmutex_unlock(&cmd_lock);
    return ready;
}

int vk_native_compute_storage_ready(const VkImagePlaneWrite *write, RcRegistryNativeAttachment *prior,
                                    RcRegistryPosition *completed_seed) {
    *prior = (RcRegistryNativeAttachment){0};
    *completed_seed = (RcRegistryPosition){0};
    VkNativeImageHold *hold = write->native;
    native_image_lock();
    const RcRegistryPosition read = {write->output.scene, write->output.ordinal - 1};
    const RcRegistryNativeRecording recording = {write->batch, vk_exec_recording_command()};
    RcRegistryNativeAttachment version;
    int ready = hold->pool_placement ? placed_plane_predecessor_locked(hold, read, recording, &version) :
        rc_registry_native_attachment_read(rc_registry_runtime(), plane_binding(hold), write->plane.birth, read, recording, &version);
    if (ready) *prior = version;
    // The immutable upload completion proves the zero initialization of this exact independent birth.
    // The original read cut records where this seed is available. It is not an authored clear ordinal.
    if (!ready && hold->storage_zero_seed) {
        uint64_t completed;
        vk_upload_progress(NULL, &completed);
        if (completed >= hold->fact.init_upload && (!rc_registry_position_valid(hold->fact.init_position) ||
                rc_registry_position_compare(hold->fact.init_position, read) <= 0)) {
            *completed_seed = read;
            ready = 1;
        }
    }
    // A recorded store to this independent image can start a native version with unknown contents
    // outside the write. A real predecessor or completed initialization is required to certify those texels.
    ready |= !hold->pool_placement && vk_native_compute_storage_prepaid_format(write->plane.recipe.format);
    plat_rmutex_unlock(&cmd_lock);
    return ready;
}

int vk_native_compute_storage_issued(const VkComputeStorageWrite *selected) {
    const VkImagePlaneWrite *write = &selected->write;
    VkNativeImageHold *hold = write->native;
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!hold || !rc_registry_position_valid(read) || (read.ordinal & 1) ||
        rc_registry_position_compare((RcRegistryPosition){read.scene,read.ordinal + 1},write->output)) return 0;
    const RcRegistryNativeRecording recording = {write->batch, vk_exec_recording_command()};
    native_image_lock();
    VkImagePlane *p = &hold->plane;
    const uint64_t image = (uint64_t)(uintptr_t)hold->image;
    const uint64_t topology = vk_native_effect_topology();
    const int independent_storage = !hold->pool_placement && vk_native_compute_storage_prepaid_format(p->recipe.format);
    const int self = hold->uses && !hold->retired && p->birth == write->plane.birth &&
        p->owner.id == write->plane.owner.id && selected->topology == topology &&
        (independent_storage || p->topology == topology);
    RcRegistryNativeAttachment before = {0};
    const int matched_prior = self && selected->prior.version &&
        (hold->pool_placement ? placed_plane_predecessor_locked(hold, read, recording, &before) :
         rc_registry_native_attachment_read(rc_registry_runtime(), plane_binding(hold), p->birth, read, recording, &before)) &&
        before.version == selected->prior.version && !rc_registry_position_compare(before.output, selected->prior.output);
    int published = 0;
    if (matched_prior && hold->pool_placement)
        published = placed_plane_write_locked(hold, write->output, recording, 0, 1);
    if (self && !hold->pool_placement) {
        // The selected native view receives the shader store. Keep its contents in this VkImage.
        // The image effect remains opaque to raw memory and other Vulkan images.
        const RcRegistryImageWriteExtent actual = {p->interval, p->owner};
        resource_effects_image_record_extents(image, &actual, 1);
        const int matching_seed = rc_registry_position_valid(selected->completed_seed) && hold->storage_zero_seed;
        const int opaque = independent_storage && !selected->prior.version &&
            !rc_registry_position_valid(selected->completed_seed);
        if ((matched_prior || matching_seed || opaque) &&
            resource_effects_image_emitted_intervals(image, &p->interval, &p->owner, 1, write->output, 0)) {
            const RcRegistryImageBinding binding = plane_binding(hold);
            published = opaque ? rc_registry_native_storage_write_opaque(rc_registry_runtime(), binding, p->birth,
                                                                         write->output, recording) :
                rc_registry_native_storage_write(rc_registry_runtime(), binding, p->birth, write->output,
                                                 recording, selected->completed_seed);
        }
        hold->storage_zero_seed = 0;
        if (published) {
            p->output = (RcRegistryPosition){0};
            rc_registry_image_hold_unordered(rc_registry_runtime(), image, &p->owner, 1);
        }
    }
    if (published) {
        // Keep the last completed store until this exact replacement part is handed or abandoned.
        if (!hold->pool_placement && matched_prior && before.completed && !hold->storage_undo &&
            !rc_registry_position_compare(hold->storage_output, before.output)) {
            VkComputeStorageUndo *undo = malloc(sizeof *undo);
            if (undo) {
                *undo = (VkComputeStorageUndo){before, write->batch};
                hold->storage_undo = undo;
            }
        }
        hold->storage_output = write->output;
        native_plane_dependency_changed();
    }
    plat_rmutex_unlock(&cmd_lock);
    return published;
}

static void native_compute_storage_finish_locked(VkNativeImageHold *hold, uint64_t part, int handed) {
    VkComputeStorageUndo *undo = hold->storage_undo;
    if (!undo || undo->part != part) return;
    if (!handed && !hold->retired && hold->plane.owner.id && hold->plane.birth == hold->fact.generation &&
        rc_registry_native_storage_cancel(rc_registry_runtime(), plane_binding(hold), hold->plane.birth,
                                          hold->storage_output, part, &undo->predecessor)) {
        hold->storage_output = undo->predecessor.output;
        native_plane_dependency_changed();
        if (rt_knob("COMPUTE_STORAGE_TRACE", "0"))
            rt_log("resource-core compute-storage restored known-unhanded part=%llu image=%p birth=%llu "
                   "prior_scene=%llu prior_ordinal=%llu prior_part=%llu",
                   (unsigned long long)part, (void *)hold->image, (unsigned long long)hold->plane.birth,
                   (unsigned long long)undo->predecessor.output.scene,
                   (unsigned long long)undo->predecessor.output.ordinal,
                   (unsigned long long)undo->predecessor.recording.part);
    }
    free(undo);
    hold->storage_undo = NULL;
}
