// Included by vk_memory.c. cmd_lock protects both the live owners and their deferred retirement.
typedef struct VkNativeRetiredView {
    VkImageView view;
    struct VkNativeRetiredView *next;
} VkNativeRetiredView;

struct VkNativeImageHold {
    VkImage image;
    VkNativeImageFact fact;
    VkNativeOutputVersion completed_output;
    VkNativeOutputTrace output_trace;
    VkImagePlane plane;
    VkTexImage immutable_plane_recipe;
    RcSourceRange *plane_projection;
    RcInterval *plane_demands;
    VkNativeImageHold *plane_next;
    RcBudgetTicket plane_charge;
    uint32_t plane_spans;
    unsigned uses;
    int output_plane;
    unsigned table_selected, table_disused, retired;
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

static VkNativeImageHold *native_image_register(VkImage image, int required) {
    VkNativeImageHold **link = native_image_link(image);
    if (!*link) {
        VkNativeImageHold *hold = calloc(1, sizeof *hold);
        if (!hold || next_native_generation == UINT64_MAX) {
            if (required) rt_fatal("vk: allocating native image owner");
            free(hold);
            return NULL;
        }
        hold->image = image;
        hold->fact.generation = ++next_native_generation;
        *link = hold;
    }
    return *link;
}

static void native_plane_forget(VkNativeImageHold *);
#include "vk_native_image_plane_memory.inc"

void vk_native_image_begin(VkImage image) {
    native_image_lock();
    VkNativeImageHold *hold = native_image_register(image, 1);
    native_plane_forget(hold);
    // A queue-ordered discard resets contents on the same placement.
    uint64_t content_epoch = hold->fact.output_content_epoch;
    if (hold->output_plane && ++content_epoch == 0) rt_fatal("vk: native output content identity exhausted");
    hold->fact = (VkNativeImageFact){.generation = hold->fact.generation, .placement = hold->fact.placement,
                                    .output_content_epoch = content_epoch};
    hold->completed_output = (VkNativeOutputVersion){0};
    hold->output_trace = (VkNativeOutputTrace){0};
    plat_rmutex_unlock(&cmd_lock);
}

static void native_image_place(VkImage image, const VkNativePlacement *placement, int output_plane) {
    native_image_lock();
    VkNativeImageHold *existing = *native_image_link(image);
    VkNativeImageHold *hold = native_image_register(image, 1);
    uint64_t generation = hold->fact.generation;
    if (existing) {
        if (hold->uses || next_native_generation == UINT64_MAX)
            rt_fatal("vk: replacing a retained native image placement");
        native_plane_forget(hold);
        generation = ++next_native_generation;
    }
    hold->fact = (VkNativeImageFact){.generation = generation, .placement = *placement,
                                    .output_content_epoch = (uint64_t)output_plane};
    hold->completed_output = (VkNativeOutputVersion){0};
    hold->output_trace = (VkNativeOutputTrace){0};
    hold->output_plane = output_plane;
    plat_rmutex_unlock(&cmd_lock);
}

void vk_native_image_place(VkImage image, const VkNativePlacement *placement) {
    native_image_place(image, placement, 0);
}

void vk_native_image_output_place(VkImage image, const VkNativePlacement *placement) {
    native_image_place(image, placement, 1);
}

void vk_native_image_table_disuse(VkImage image, int disused) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    if (hold && hold->table_selected) {
        __atomic_store_n(&hold->table_disused, (unsigned)disused, __ATOMIC_RELEASE);
        if (disused && hold->uses) vk_exec_texture_publications_request_reclaim();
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

VkNativeImageHold *vk_native_image_acquire_owned(VkImage image) {
    native_image_lock();
    VkNativeImageHold *hold = native_image_register(image, 1);
    if (hold->uses == UINT_MAX) rt_fatal("vk: native image use count exhausted");
    hold->uses++;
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

VkNativeImageHold *vk_native_image_hold_selected(VkImage image) {
    if (!image) return NULL;
    native_image_lock();
    // The renderer has selected this live VkImage and view under the texture lock. Establish only
    // lifetime custody. An existing canonical placement and content epoch remain untouched.
    VkNativeImageHold *hold = native_image_register(image, 0);
    if (hold) {
        if (hold->uses == UINT_MAX) rt_fatal("vk: native image use count exhausted");
        hold->uses++;
        hold->table_selected = 1;
    }
    plat_rmutex_unlock(&cmd_lock);
    return hold;
}

int vk_native_image_hold_retired(const VkNativeImageHold *hold) {
    return hold && (__atomic_load_n(&hold->retired, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&hold->table_disused, __ATOMIC_ACQUIRE));
}

int vk_native_image_hold_matches(const VkNativeImageHold *hold, VkImage image) {
    return hold && image && hold->image == image;
}

void vk_native_image_retain(VkNativeImageHold *hold) {
    if (!hold) return;
    native_image_lock();
    if (!hold->uses || hold->uses == UINT_MAX) rt_fatal("vk: invalid native image custody retain");
    hold->uses++;
    plat_rmutex_unlock(&cmd_lock);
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

// Completion owns the historical written region. A newer or unknown effect can still prevent its reuse.
void vk_native_image_output_complete(const VkNativeOutputVersion *version) {
    native_image_lock();
    VkNativeImageHold *hold = version->target.hold;
    if (hold->uses && hold->fact.generation == version->target.owner && hold->image == version->target.image &&
        hold->fact.output_content_epoch == version->target.content_epoch &&
        (rc_registry_position_compare(hold->completed_output.position, version->position) < 0 ||
         (!rc_registry_position_compare(hold->completed_output.position, version->position) &&
          hold->completed_output.batch < version->batch))) {
        hold->completed_output = *version;
        hold->completed_output.target.hold = NULL;
    }
    plat_rmutex_unlock(&cmd_lock);
}

int vk_native_image_output_completed(VkNativeImageHold *hold, RcRegistryPosition at, uint64_t batch, VkNativeOutputVersion *out) {
    native_image_lock();
    int current = hold->uses && hold->completed_output.coverage.full && hold->completed_output.batch == batch &&
        hold->completed_output.target.content_epoch == hold->fact.output_content_epoch &&
        rc_registry_position_compare(hold->completed_output.position, at) == 0;
    if (current) *out = hold->completed_output;
    plat_rmutex_unlock(&cmd_lock);
    return current;
}

static VkNativeImageHold *native_image_detach(VkImage image) {
    VkNativeImageHold **link = native_image_link(image);
    VkNativeImageHold *hold = *link;
    if (hold) {
        *link = hold->next;
        hold->next = NULL;
        __atomic_store_n(&hold->retired, 1, __ATOMIC_RELEASE);
        if (hold->table_selected && hold->uses) vk_exec_texture_publications_request_reclaim();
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
