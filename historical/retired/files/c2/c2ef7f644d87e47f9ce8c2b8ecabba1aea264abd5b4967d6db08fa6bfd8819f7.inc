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

void vk_native_image_begin(VkImage image) {
    native_image_lock();
    VkNativeImageHold **link = native_image_link(image);
    if (!*link) {
        VkNativeImageHold *hold = calloc(1, sizeof *hold);
        if (!hold || next_native_generation == UINT64_MAX)
            rt_fatal("vk: allocating native image owner");
        hold->image = image;
        hold->fact.generation = ++next_native_generation;
        *link = hold;
    } else {
        // A queue-ordered discard can reset content facts without changing the physical instance.
        (*link)->fact = (VkNativeImageFact){.generation = (*link)->fact.generation};
    }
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

VkNativeImageHold *vk_native_image_acquire(VkImage image) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    if (hold) {
        if (hold->uses == UINT_MAX) rt_fatal("vk: native image use count exhausted");
        hold->uses++;
    }
    plat_rmutex_unlock(&cmd_lock);
    return hold;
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
        if (writer) hold->fact.producer = *writer;
    }
    plat_rmutex_unlock(&cmd_lock);
    return held;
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
