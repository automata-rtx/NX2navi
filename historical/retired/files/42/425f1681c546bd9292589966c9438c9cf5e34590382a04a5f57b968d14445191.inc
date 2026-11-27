// Included by vk_memory.c. cmd_lock protects both the live owners and their deferred retirement.
typedef struct VkNativeRetiredView {
    VkImageView view;
    struct VkNativeRetiredView *next;
} VkNativeRetiredView;

struct VkNativeImageHold {
    VkImage image;
    VkNativeImageFact fact;
    unsigned uses;
    VkNativeRetiredView *views;
    struct VkNativeImageHold *next;
};

enum { NATIVE_IMAGE_BUCKETS = 512 };
static VkNativeImageHold *native_image_owners[NATIVE_IMAGE_BUCKETS];
static uint64_t next_native_generation;

static VkNativeImageHold **native_image_link(VkImage image) {
    uint64_t key = (uint64_t)(uintptr_t)image;
    key ^= key >> 33;
    key *= UINT64_C(0xff51afd7ed558ccd);
    key ^= key >> 33;
    VkNativeImageHold **link = &native_image_owners[key & (NATIVE_IMAGE_BUCKETS - 1)];
    while (*link && (*link)->image != image) link = &(*link)->next;
    return link;
}

static void native_image_lock(void) {
    plat_once(&cmd_once, cmd_init, NULL);
    plat_rmutex_lock(&cmd_lock);
}

static VkNativeImageHold *native_image_register(VkImage image) {
    VkNativeImageHold **link = native_image_link(image);
    if (!*link) {
        VkNativeImageHold *hold = calloc(1, sizeof *hold);
        if (!hold || next_native_generation == UINT64_MAX)
            rt_fatal("vk: allocating native image owner");
        hold->image = image;
        hold->fact.generation = ++next_native_generation;
        *link = hold;
    }
    return *link;
}

void vk_native_image_begin(VkImage image) {
    native_image_lock();
    VkNativeImageHold *hold = native_image_register(image);
    // A queue-ordered discard resets contents on the same placement.
    hold->fact = (VkNativeImageFact){.generation = hold->fact.generation, .placement = hold->fact.placement};
    plat_rmutex_unlock(&cmd_lock);
}

void vk_native_image_place(VkImage image, const VkNativePlacement *placement) {
    native_image_lock();
    VkNativeImageHold *existing = *native_image_link(image);
    VkNativeImageHold *hold = native_image_register(image);
    uint64_t generation = hold->fact.generation;
    if (existing) {
        if (hold->uses || next_native_generation == UINT64_MAX)
            rt_fatal("vk: replacing a retained native image placement");
        generation = ++next_native_generation;
    }
    hold->fact = (VkNativeImageFact){.generation = generation, .placement = *placement};
    plat_rmutex_unlock(&cmd_lock);
}

int vk_native_image_busy(VkImage image) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    int busy = hold && hold->uses;
    plat_rmutex_unlock(&cmd_lock);
    return busy;
}

void vk_native_image_init(VkImage image, VkNativeImageInit init, RcRegistryPosition at,
                          uint64_t fence, uint64_t upload) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    if (hold) {
        hold->fact.init = init;
        hold->fact.init_position = at;
        hold->fact.init_fence = fence;
        hold->fact.init_upload = upload;
        hold->fact.producer = (VkNativeImageIssue){0};
        hold->fact.guest_clear = hold->fact.producer_clear = (VkNativeImageIssue){0};
        hold->fact.content_image.image = VK_NULL_HANDLE;
    }
    plat_rmutex_unlock(&cmd_lock);
}

void vk_native_image_effect(VkImage image, RcRegistryPosition at) {
    if (!rc_registry_position_valid(at)) return;
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    if (hold) hold->fact.last_effect = at;
    plat_rmutex_unlock(&cmd_lock);
}

static VkNativeImageHold *native_image_acquire(VkImage image, const VkNativeMapping *mapping,
                                               VkNativeMappingQualification *qualification) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    if (hold && qualification) qualification->owner = hold->fact.generation;
    if (hold && mapping && (mapping->interval.mapping || hold->fact.placement.original.interval.mapping) &&
        !vk_native_mapping_equal(&hold->fact.placement.original, mapping)) {
        if (qualification && qualification->result == VK_NATIVE_MAP_OK)
            qualification->result = hold->fact.placement.original.interval.mapping ? VK_NATIVE_MAP_CHANGED : VK_NATIVE_MAP_PRIVATE;
        hold = NULL;
    }
    if (hold) {
        if (hold->uses == UINT_MAX) rt_fatal("vk: native image use count exhausted");
        hold->uses++;
    }
    plat_rmutex_unlock(&cmd_lock);
    return hold;
}

VkNativeImageHold *vk_native_image_acquire(VkImage image) {
    return native_image_acquire(image, NULL, NULL);
}

VkNativeImageHold *vk_native_image_acquire_mapping(VkImage image, const VkNativeMapping *mapping,
                                                  VkNativeMappingQualification *qualification) {
    return native_image_acquire(image, mapping, qualification);
}

void vk_native_image_release(VkNativeImageHold *hold) {
    native_image_lock();
    if (!hold->uses) rt_fatal("vk: releasing uncaptured native image");
    hold->uses--;
    plat_rmutex_unlock(&cmd_lock);
}

int vk_native_image_fact(VkNativeImageHold *hold, VkNativeImageFact *fact,
                         const VkNativeImageIssue *writer) {
    native_image_lock();
    int held = hold && hold->uses;
    if (held) {
        *fact = hold->fact;
        if (writer) {
            hold->fact.producer = *writer;
            hold->fact.content_image.image = VK_NULL_HANDLE;
            const VkNativeImageIssue clear = hold->fact.guest_clear;
            hold->fact.producer_clear = (VkNativeImageIssue){0};
            if (clear.batch && clear.batch == writer->batch && clear.fence == writer->fence &&
                rc_registry_position_compare(clear.position, hold->fact.last_effect) == 0 &&
                rc_registry_position_compare(clear.position, writer->position) < 0)
                hold->fact.producer_clear = clear;
            fact->producer_clear = hold->fact.producer_clear;
        }
    }
    plat_rmutex_unlock(&cmd_lock);
    return held;
}

void vk_native_image_guest_clear(VkNativeImageHold *hold, const VkNativeImageIssue *clear) {
    native_image_lock();
    if (hold->uses && hold->fact.placement.original.interval.mapping) {
        hold->fact.guest_clear = *clear;
        hold->fact.last_effect = clear->position;
        hold->fact.producer = hold->fact.producer_clear = (VkNativeImageIssue){0};
        hold->fact.content_image.image = VK_NULL_HANDLE;
    }
    plat_rmutex_unlock(&cmd_lock);
}

int vk_native_image_publish_content(VkNativeImageHold *hold, const VkNativeImageIssue *writer,
                                    const VkTexImage *image, uint64_t serial, uint32_t slot) {
    native_image_lock();
    int accepted = hold->uses && hold->image == image->image && hold->fact.producer.batch == writer->batch &&
        hold->fact.producer.view == writer->view && !rc_registry_position_compare(hold->fact.producer.position, writer->position) &&
        hold->fact.producer_clear.batch == writer->batch;
    if (accepted) {
        hold->fact.content_image = *image;
        hold->fact.content_serial = serial;
        hold->fact.content_slot = slot;
    }
    plat_rmutex_unlock(&cmd_lock);
    return accepted;
}

static VkNativeImageHold *native_image_detach(VkImage image) {
    VkNativeImageHold **link = native_image_link(image);
    VkNativeImageHold *hold = *link;
    if (hold) {
        *link = hold->next;
        hold->next = NULL;
    }
    return hold;
}

void vk_defer_image_owned_view(VkImage image, VkImageView view) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    if (hold && hold->uses) {
        VkNativeRetiredView *retired = malloc(sizeof *retired);
        if (!retired) rt_fatal("vk: deferring native image view");
        *retired = (VkNativeRetiredView){view, hold->views};
        hold->views = retired;
    } else {
        vk_defer_view(view);
    }
    plat_rmutex_unlock(&cmd_lock);
}
