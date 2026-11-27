// Retain the last observed invalidation of each watched native birth until its copy lookup.
typedef struct {
    const char *reason;
    RcRegistryPosition at, prior, seed, layout;
    RcRegistryNativeAttachment version;
    VkDeviceMemory writer_memory;
    uint64_t birth, owner, batch, command, writer_birth;
    VkDeviceSize writer_offset, writer_bytes;
    VkImage image, writer;
} PlacedLifecycleEvent;

static PlacedLifecycleEvent placed_lifecycle_events[128];

static int placed_lifecycle_on(const VkNativeImageHold *hold) {
    static int enabled = -1;
    if (enabled < 0) enabled = rt_knob("PLACED_LIFECYCLE_TRACE", "0") != 0;
    return enabled && hold && hold->pool_placement && hold->plane.birth &&
        hold->plane.recipe.format == VK_FORMAT_D32_SFLOAT;
}

static const PlacedLifecycleEvent *placed_lifecycle_find(const VkNativeImageHold *hold) {
    const PlacedLifecycleEvent *event = &placed_lifecycle_events[hold->plane.birth % 128];
    return event->birth == hold->plane.birth && event->owner == hold->plane.owner.id &&
        event->image == hold->image ? event : NULL;
}

static void placed_lifecycle_lost(const VkNativeImageHold *hold, const VkNativeImageHold *writer,
                                  const char *reason, RcRegistryPosition at, uint64_t part) {
    if (!placed_lifecycle_on(hold)) return;
    const VkImagePlane *plane = &hold->plane;
    if (!rc_registry_position_valid(at)) {
        at = vk_exec_resource_position();
        if (rc_registry_position_valid(at)) at.ordinal |= 1;
    }
    const RcRegistryImageBinding binding = {(uint64_t)(uintptr_t)hold->image, plane->owner};
    RcRegistryNativeAttachment version = {0};
    rc_registry_placed_image_version(rc_registry_runtime(), binding, plane->birth,
        (RcRegistryPosition){UINT64_MAX, UINT64_MAX}, &version);
    // A cleanup of already-invalid state is less informative than the event that lost a live version.
    const PlacedLifecycleEvent *previous = placed_lifecycle_find(hold);
    if (!version.version && previous && (previous->version.version ||
        (!rc_registry_position_valid(plane->output) && !rc_registry_position_valid(hold->placed_layout.at.initialized)))) return;
    const VkNativePlacement *source = writer ? &writer->fact.placement : NULL;
    PlacedLifecycleEvent *event = &placed_lifecycle_events[plane->birth % 128];
    *event = (PlacedLifecycleEvent){
        .reason = reason, .at = at, .prior = plane->output, .seed = plane->initialization.initialized,
        .layout = hold->placed_layout.at.initialized, .version = version, .birth = plane->birth,
        .owner = plane->owner.id, .batch = part, .command = vk_exec_recording_command(),
        .image = hold->image,
        .writer = writer ? writer->image : VK_NULL_HANDLE, .writer_birth = writer ? writer->plane.birth : 0,
        .writer_memory = source ? source->memory : VK_NULL_HANDLE, .writer_offset = source ? source->offset : 0,
        .writer_bytes = source ? source->size : 0,
    };
}

static void placed_lifecycle_copy(const VkNativeImageHold *hold, RcRegistryPosition at, int shape,
                                 const RcRegistryNativeAttachment *version) {
    if (!placed_lifecycle_on(hold)) return;
    static unsigned reports[2];
    const unsigned world = frame_step_world_us() >= 0;
    if (reports[world] >= 12) return;
    reports[world]++;
    const PlacedLifecycleEvent *found = placed_lifecycle_find(hold);
    const PlacedLifecycleEvent event = found ? *found : (PlacedLifecycleEvent){0};
    const VkImagePlane *p = &hold->plane;
    const VkNativePlacement *memory = &hold->fact.placement;
    rt_log("resource-core placed-lifecycle copy world=%u scene=%llu ordinal=%llu image=%p birth=%llu owner=%llu "
           "width=%u height=%u memory=%p offset=%llu bytes=%llu shape=%d version=%llu completed=%d "
           "prior_scene=%llu prior_ordinal=%llu prior_part=%llu seed_scene=%llu seed_ordinal=%llu "
           "layout_scene=%llu layout_ordinal=%llu loss=%s loss_scene=%llu loss_ordinal=%llu "
           "loss_part=%llu loss_cb=%#llx loss_version=%llu loss_prior_scene=%llu loss_prior_ordinal=%llu "
           "loss_prior_part=%llu loss_prior_completed=%d loss_seed_scene=%llu loss_seed_ordinal=%llu "
           "loss_layout_scene=%llu loss_layout_ordinal=%llu writer=%p writer_birth=%llu writer_memory=%p "
           "writer_offset=%llu writer_bytes=%llu",
           world, (unsigned long long)at.scene, (unsigned long long)at.ordinal, (void *)hold->image,
           (unsigned long long)p->birth, (unsigned long long)p->owner.id, p->recipe.width, p->recipe.height,
           (void *)memory->memory, (unsigned long long)memory->offset, (unsigned long long)memory->size, shape,
           (unsigned long long)(version ? version->version : 0), version ? version->completed : 0,
           (unsigned long long)p->output.scene, (unsigned long long)p->output.ordinal, (unsigned long long)p->batch,
           (unsigned long long)p->initialization.initialized.scene, (unsigned long long)p->initialization.initialized.ordinal,
           (unsigned long long)hold->placed_layout.at.initialized.scene,
           (unsigned long long)hold->placed_layout.at.initialized.ordinal, event.reason ? event.reason : "unobserved",
           (unsigned long long)event.at.scene, (unsigned long long)event.at.ordinal, (unsigned long long)event.batch,
           (unsigned long long)event.command, (unsigned long long)event.version.version, (unsigned long long)event.prior.scene,
           (unsigned long long)event.prior.ordinal, (unsigned long long)event.version.recording.part, event.version.completed,
           (unsigned long long)event.seed.scene, (unsigned long long)event.seed.ordinal, (unsigned long long)event.layout.scene,
           (unsigned long long)event.layout.ordinal, (void *)event.writer, (unsigned long long)event.writer_birth,
           (void *)event.writer_memory, (unsigned long long)event.writer_offset, (unsigned long long)event.writer_bytes);
}
