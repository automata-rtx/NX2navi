/* A direct copy retains a single exact source and destination at the original command cut. */
typedef struct {
    const VkTexImage *image;
    VkImagePlane plane;
    RcRegistryPosition output;
    uint64_t physical_version;
    int projected;
} NativeTransferSource;

static int transfer_plane_shape(const Sub *s, const tex_t *texture, const view_t *view, int has_view) {
    const VkTexImage *img = s->img;
    return img && img->type == VK_IMAGE_TYPE_2D && img->layers == 1 && img->levels == 1 &&
        img->samples == 1 && img->depth == 1 && img->aspect == s->aspect && !img->bound && !img->mirrored &&
        !s->z && s->nz == 1 && !s->level && !s->layer0 && s->bw == 1 && s->bh == 1 &&
        (!has_view || ((!view->set_format || view->format == texture->d.format) &&
            (!view->set_target || view->target == NVN_TEXTURE_TARGET_2D) &&
            (!view->set_levels || (!view->base_level && view->nlevels == 1)) &&
            (!view->set_layers || (!view->min_layer && view->nlayers == 1))));
}

static NativeTransferSource transfer_source(const Sub *s, const p_copy_t2t *p, uint64_t fence) {
    NativeTransferSource retained = {0};
    RcRegistryPosition read = vk_exec_resource_position();
    retained.image = vk_texture_plane_load(p->src, &p->sv, p->has_sv, VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                           read, fence, s->img->image, &retained.plane, NULL);
    if (retained.image) {
        retained.projected = 1;
        retained.output = retained.plane.output;
        return retained;
    }
    if (!(s->img->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) return retained;
    uint64_t read_part = 0;
    RcRegistryNativeAttachment version;
    retained.image = vk_texture_attachment_load(p->src, s->img, read, fence,
                                                 &retained.plane, &version, &read_part);
    if (retained.image) {
        retained.physical_version = version.version;
        retained.output = version.output;
    }
    return retained;
}

static void transfer_plane_decline(const char *reason, const Sub *src, const Sub *dst) {
    if (!rt_knob("NATIVE_TRANSFER_TRACE", "0") || frame_step_world_us() < 0) return;
    static unsigned reports;
    if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) >= 12) return;
    RcRegistryPosition at = vk_exec_resource_position();
    rt_log("resource-core transfer-plane qualification copy=t2t result=%s scene=%llu ordinal=%llu "
           "src=%p dst=%p format=%u aspect=%u width=%u height=%u",
           reason, (unsigned long long)at.scene, (unsigned long long)at.ordinal,
           (void *)src->img->image, (void *)dst->img->image, (unsigned)src->img->format, (unsigned)src->aspect,
           dst->w, dst->h);
}

static void transfer_plane_receipt(const NativeTransferSource *source, const VkImagePlaneWrite *dest,
                                   const Sub *s, const Sub *d, int projected) {
    if (!rt_knob("NATIVE_TRANSFER_TRACE", "0")) return;
    // Keep separate budgets for startup and world. The receipt is emitted only after the registered copy output.
    static unsigned reported[2];
    const unsigned world = frame_step_world_us() >= 0;
    if (__atomic_fetch_add(&reported[world], 1, __ATOMIC_RELAXED) >= 24) return;
    rt_log("resource-core transfer-plane issued copy=t2t domain=%s world=%u format=%u aspect=%u "
           "scene=%llu ordinal=%llu part=%llu source_scene=%llu source_ordinal=%llu source_version=%llu "
           "source_image=%p source_owner=%llu source_birth=%llu source_mapping=%llu "
           "destination_image=%p destination_owner=%llu destination_birth=%llu destination_mapping=%llu "
           "sx=%d sy=%d dx=%d dy=%d w=%u h=%u full=%d",
           projected ? "mapped" : "native-only", world, (unsigned)d->img->format, (unsigned)d->aspect,
           (unsigned long long)dest->output.scene, (unsigned long long)dest->output.ordinal,
           (unsigned long long)dest->batch, (unsigned long long)source->output.scene,
           (unsigned long long)source->output.ordinal, (unsigned long long)source->physical_version,
           (void *)source->image->image, (unsigned long long)source->plane.owner.id,
           (unsigned long long)source->plane.birth, (unsigned long long)source->plane.interval.mapping,
           (void *)d->img->image, (unsigned long long)dest->plane.owner.id,
           (unsigned long long)dest->plane.birth, (unsigned long long)dest->plane.interval.mapping,
           s->x, s->y, d->x, d->y, d->w, d->h, !dest->preserves);
}
