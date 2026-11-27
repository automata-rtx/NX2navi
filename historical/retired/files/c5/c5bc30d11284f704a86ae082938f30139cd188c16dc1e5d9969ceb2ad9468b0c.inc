// Native-only storage updates share the attachment ledger and recording part lifetime.
int vk_native_compute_storage_read(VkImage image, const VkNativeMapping *mapping, RcRegistryPosition read,
        RcRegistryNativeRecording recording, VkComputeStorageRead *out) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    const VkImagePlane *p = hold ? &hold->plane : NULL;
    RcRegistryNativeAttachment version = {0};
    int ready = p && !hold->retired && p->owner.id && p->birth == hold->fact.generation &&
        vk_native_mapping_equal(mapping, &hold->fact.placement.original) &&
        p->topology == vk_native_effect_topology() && rc_registry_position_valid(hold->storage_output);
    if (ready) {
        ready = hold->pool_placement ? placed_plane_predecessor_locked(hold, read, recording, &version) :
            rc_registry_native_attachment_read(rc_registry_runtime(), plane_binding(hold), p->birth, read, recording, &version);
        ready = ready && !rc_registry_position_compare(version.output, hold->storage_output);
    }
    rt_log("fixture storage reader lineage: image=%p owner=%llu birth=%llu mapping=%llu wanted-mapping=%llu "
           "storage-cut=%llu/%llu current-part=%llu seen-version=%llu seen-completed=%d topology=%llu/%llu ready=%d",
        (void *)image, (unsigned long long)(p ? p->owner.id : 0), (unsigned long long)(p ? p->birth : 0),
        (unsigned long long)(p ? p->interval.mapping : 0), (unsigned long long)mapping->interval.mapping,
        (unsigned long long)(hold ? hold->storage_output.scene : 0),
        (unsigned long long)(hold ? hold->storage_output.ordinal : 0), (unsigned long long)recording.part,
        (unsigned long long)version.version, version.completed, (unsigned long long)(p ? p->topology : 0),
        (unsigned long long)vk_native_effect_topology(), ready);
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
        rt_log("fixture storage completed zero: required=%llu completed=%llu init=%llu/%llu read=%llu/%llu",
            (unsigned long long)hold->fact.init_upload, (unsigned long long)completed,
            (unsigned long long)hold->fact.init_position.scene, (unsigned long long)hold->fact.init_position.ordinal,
            (unsigned long long)read.scene, (unsigned long long)read.ordinal);
        if (completed >= hold->fact.init_upload && (!rc_registry_position_valid(hold->fact.init_position) ||
                rc_registry_position_compare(hold->fact.init_position, read) <= 0)) {
            *completed_seed = read;
            ready = 1;
        }
    }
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
    const int self = hold->uses && !hold->retired && p->birth == write->plane.birth &&
        p->owner.id == write->plane.owner.id && p->topology == vk_native_effect_topology();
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
        published = (matched_prior || matching_seed) &&
            resource_effects_image_emitted_intervals(image, &p->interval, &p->owner, 1, write->output, 0) &&
            rc_registry_native_storage_write(rc_registry_runtime(), plane_binding(hold), p->birth,
                                             write->output, recording, selected->completed_seed);
        hold->storage_zero_seed = 0;
        if (published) {
            p->output = (RcRegistryPosition){0};
            rc_registry_image_hold_unordered(rc_registry_runtime(), image, &p->owner, 1);
        }
    }
    if (published) {
        hold->storage_output = write->output;
        native_plane_dependency_changed();
    }
    plat_rmutex_unlock(&cmd_lock);
    return published;
}
