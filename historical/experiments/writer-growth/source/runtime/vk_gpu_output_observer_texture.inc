// Read diagnostic facts under the texture lock, without taking a native/material hold or resolving a slot.
typedef struct {
    const Tex *owner;
    VkImage image;
    uint64_t birth;
    VkNativeMapping original;
    VkGpuOutputEffect seed, previous;
} GpuOutputPlane;

static GpuOutputPlane gpu_output_planes[8];
static uint64_t gpu_output_birth;

static GpuOutputPlane *gpu_output_plane(VkImage image) {
    for (unsigned i = 0; image && i < sizeof gpu_output_planes / sizeof *gpu_output_planes; ++i)
        if (gpu_output_planes[i].image == image) return &gpu_output_planes[i];
    return NULL;
}

static int gpu_output_shape(const Tex *e) {
    const VkTexImage *image = &e->pub;
    return image->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 &&
        image->type == VK_IMAGE_TYPE_2D && image->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
        image->levels == 1 && image->layers == 1 && image->samples == 1 &&
        image->width == 2580 && image->height == 1080 && nvn_gpu_only(e->key.addr) &&
        e->t.L.size == UINT64_C(0xb64000);
}

static void gpu_output_replaced(const Tex *e, VkImage old, VkImage next) {
    if (!vk_gpu_output_observer_on()) return;
    GpuOutputPlane *plane = gpu_output_plane(old);
    if (plane && plane->owner == e) *plane = (GpuOutputPlane){0};
    if (!next || !gpu_output_shape(e) || gpu_output_birth == UINT64_MAX) return;
    for (unsigned i = 0; i < sizeof gpu_output_planes / sizeof *gpu_output_planes; ++i) {
        if (gpu_output_planes[i].image) continue;
        GpuOutputPlane *entry = &gpu_output_planes[i];
        *entry = (GpuOutputPlane){.owner = e, .image = next, .birth = ++gpu_output_birth};
        vk_native_mapping_probe(&e->t, &entry->original);
        return;
    }
}

static void gpu_output_record_locked(GpuOutputPlane *plane, unsigned kind, uint64_t upload) {
    const uint64_t fence = vk_exec_recording_fence();
    VkGpuOutputEffect effect = {.position = vk_exec_resource_position(), .fence = fence, .kind = kind,
        .upload = upload, .revision = plane->owner->content_revision};
    if (!upload) effect.batch = gpu_output_batch_track_locked(fence);
    plane->previous = effect;
    switch (kind) {
    case GPU_OUTPUT_DISCARD:
        plane->seed = (VkGpuOutputEffect){0};
        break;
    case GPU_OUTPUT_INIT_CLEAR: case GPU_OUTPUT_CLEAR:
    case GPU_OUTPUT_COPY_BUFFER: case GPU_OUTPUT_COPY_IMAGE:
        plane->seed = effect;
        break;
    default:
        break;
    }
}

void vk_gpu_output_note(VkImage image, unsigned kind, uint64_t upload) {
    if (!vk_gpu_output_observer_on()) return;
    lock();
    GpuOutputPlane *plane = gpu_output_plane(image);
    if (plane) gpu_output_record_locked(plane, kind, upload);
    unlock();
}

int vk_gpu_output_selection_locked(int id, VkImage image, VkGpuOutputObservation *observed) {
    const GpuOutputPlane *plane = gpu_output_plane(image);
    if (!plane || id < 0 || id >= ntslots || !tslots[id].used) return 0;
    const TexSlot *slot = &tslots[id];
    const Tex *effective = plane->owner;
    if (effective->pub.image != image || !effective->alloc || effective->bound_to || effective->pub.gone)
        return 0;
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 0);
    *observed = (VkGpuOutputObservation){.image = image, .birth = plane->birth,
        .birth_mapping = plane->original.interval.mapping, .batch = batch ? batch->id : 0,
        .revision = effective->content_revision, .registration = sinfo[id] >> 16,
        .requested_serial = slot->t.serial, .selected_serial = effective->t.serial,
        .requested_format = slot->t.d.format, .selected_format = effective->t.d.format,
        .requested_view = slot->has_view && slot->v.set_format ? slot->v.format : 0,
        .seed = plane->seed, .previous = plane->previous};
    if (observed->previous.revision != observed->revision)
        observed->previous = (VkGpuOutputEffect){.kind = GPU_OUTPUT_UNKNOWN};
    vk_native_mapping_probe(&slot->t, &observed->requested);
    vk_native_mapping_probe(&effective->t, &observed->selected);
    observed->mapping_still_birth = vk_native_mapping_equal(&plane->original, &observed->selected);
    return observed->registration && observed->requested_serial && observed->selected_serial;
}
