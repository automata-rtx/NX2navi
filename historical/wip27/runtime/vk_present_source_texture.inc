struct VkTexturePresentSource {
    VkPresentSourceInfo value;
    TextureUseNode material;
    VkNativeImageHold *native;
};

static uint64_t present_source_next;

static int present_source_retain_material(VkTexturePresentSource *source, TextureMaterialInstance *instance) {
    if (texture_uses.nodes == TEXTURE_USE_LIMIT) return 0;
    RcLifetimeResult r = instance->use_head ?
        texture_material_use_fork(&instance->use_head->use, &source->material.use) :
        texture_material_use_begin(instance->material, &source->material.use);
    if (r != RC_LIFETIME_OK) return 0;
    if (source->material.use.instance != instance) rt_fatal("vk: stale present material instance");
    source->material.instance_next = instance->use_head;
    if (instance->use_head) instance->use_head->instance_prev = &source->material;
    instance->use_head = &source->material;
    texture_uses.nodes++;
    texture_uses.present_material_nodes++;
    source->value.native_owner = instance->value.id;
    return 1;
}

static int present_observe_mode = -1;

static int present_trace_mode(void) {
    int selected = __atomic_load_n(&present_observe_mode, __ATOMIC_RELAXED);
    if (selected < 0) {
        selected = rt_knob("PRESENT_SOURCE_TRACE", "0");
        __atomic_store_n(&present_observe_mode, selected, __ATOMIC_RELAXED);
    }
    return selected;
}

int vk_present_observe_on(void) {
    return present_trace_mode() != 0;
}

int vk_present_observe_initialized(void) {
    return __atomic_load_n(&present_observe_mode, __ATOMIC_RELAXED) > 0;
}

int vk_texture_present_trace(uint64_t frame) {
    const int mode = present_trace_mode();
    return mode == 2 || (mode == 1 && frame % 120 == 0);
}

#include "vk_present_writer.inc"

VkTexturePresentSource *vk_texture_present_capture(const tex_t *t, uint64_t frame, VkTexImage *selected) {
    *selected = (VkTexImage){0};
    if (!t || !t->mem) return NULL;
    lock();
    Tex *e = texture_get_locked(t);
    if (!e || !e->pub.image) { unlock(); return NULL; }
    *selected = e->pub;
    if (!(selected->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) { unlock(); return NULL; }
    vk_hdr_present_source(&e->pub, &selected->image, &selected->format);
    if (vk_texture_present_trace(frame))
        rt_log("resource-core present-source selected frame=%llu serial=%llu plane=%p image=%p occurrence=%#llx "
               "pool_flags=%#x owned=%d aliased=%d hdr_redirect=%d raw_format=%u format=%u extent=%ux%u",
               (unsigned long long)frame, (unsigned long long)t->serial, (void *)e->pub.image, (void *)selected->image,
               (unsigned long long)(uintptr_t)t->mem, (unsigned)t->pool_flags, !!e->alloc, !!e->bound_to,
               selected->image != e->pub.image, (unsigned)e->pub.format, (unsigned)selected->format,
               selected->width, selected->height);

    if (e->pub.gone || selected->image != e->pub.image || e->t.serial != t->serial || !t->serial ||
        selected->type != VK_IMAGE_TYPE_2D || selected->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        selected->levels != 1 || selected->layers != 1 || selected->samples != 1 ||
        !(selected->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        unlock();
        return NULL;
    }
    TextureMaterialInstance *material = content_use_image_find(selected->image);
    if (!material && (!e->alloc || e->bound_to)) { unlock(); return NULL; }

    VkTexturePresentSource *source = calloc(1, sizeof *source);
    if (!source) rt_fatal("vk: allocating retained presentation source");
    if (material) {
        if (!present_source_retain_material(source, material)) {
            free(source);
            unlock();
            return NULL;
        }
    } else {
        source->native = vk_native_image_acquire_owned(selected->image);
        VkNativeImageFact fact;
        if (!vk_native_image_fact(source->native, &fact, NULL)) rt_fatal("vk: missing live present allocation");
        source->value.native_owner = fact.generation;
    }
    if (present_source_next == UINT64_MAX) rt_fatal("vk: present source generation exhausted");
    source->value.id = ++present_source_next;
    source->value.image = selected->image;
    source->value.format = selected->format;
    source->value.width = selected->width;
    source->value.height = selected->height;
    source->value.texture_serial = t->serial;
    source->value.recorded_through = vk_sync_issued();
    if (vk_texture_present_trace(frame)) present_writer_selected(t->serial, &source->value);
    unlock();
    return source;
}

VkPresentSourceInfo vk_texture_present_source_info(const VkTexturePresentSource *source) {
    return source ? source->value : (VkPresentSourceInfo){0};
}

void vk_texture_present_release(VkTexturePresentSource *source) {
    if (!source) return;
    TextureMaterialInstance *material = source->material.use.instance;
    if (material) {
        lock();
        texture_use_unlink(&source->material);
        texture_material_require(texture_material_use_cancel(&source->material.use));
        texture_uses.nodes--;
        texture_uses.present_material_nodes--;
        const int reclaimed = texture_material_instance_defer_ready(material);
        content_defer_instance(material);
        unlock();
        if (reclaimed) resource_core_budget_progress();
    } else {
        vk_native_image_release(source->native);
    }
    free(source);
}
