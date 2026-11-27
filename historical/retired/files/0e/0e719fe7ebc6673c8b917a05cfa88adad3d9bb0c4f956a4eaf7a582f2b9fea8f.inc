// Included by vk_memory.c. cmd_lock protects both the live owners and their deferred retirement.
typedef struct VkNativeRetiredView {
    VkImageView view;
    struct VkNativeRetiredView *next;
} VkNativeRetiredView;

typedef struct {
    RcRegistryNativeAttachment predecessor;
    uint64_t part;
} VkComputeStorageUndo;

enum { COMPUTE_PROJECTION_PENDING = 1, COMPUTE_PROJECTION_OWNED };

struct VkNativeImageHold {
    VkImage image;
    VkNativeImageFact fact;
    VkNativeOutputVersion completed_output;
    VkNativeOutputTrace output_trace;
    VkImagePlane plane;
    // Binding metadata for the same registry-owned native version, cleared with its physical birth.
    RcRegistryPosition storage_output;
    VkComputeStorageUndo *storage_undo;
    int storage_zero_seed, storage_prepaid;
    VkTexImage immutable_plane_recipe;
    RcSourceRange *plane_projection;
    RcInterval *plane_demands;
    VkNativeImageHold *plane_next;
    RcBudgetTicket plane_charge;
    uint32_t plane_spans;
    VkPlacedLayout placed_layout;
    RcRegistryOpaqueFrontier placed_frontier;
    PoolRec *pool_placement;
    struct VkNativeImageHold *pool_next;
    unsigned uses;
    int output_plane;
    unsigned table_selected, table_disused, retired;
    VkNativeRetireWatch *retire_watches;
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

static void native_plane_forget(VkNativeImageHold *, int replaced);
#include "vk_native_image_plane_memory.inc"

// Hold the selected allocation across the real bind and until the image is destroyed.
// A physical bind can have an empty original interval if its guest normalization is unavailable.
int vk_native_pool_image_bind(const tex_t *texture, const VkMemSpan *selected, VkImage image,
                              const VkMemoryRequirements *requirements, VkNativePlacement *out) {
    if (!texture || !selected || !selected->alloc || !image || !requirements->size ||
        !requirements->alignment || selected->alloc_offset % requirements->alignment) return 0;
    VkNativeMapping mapping = {0};
    PoolRec *pool = NULL;
    VkNativePlacement placement = {0};
    plat_mutex_lock_shared(&pool_lock);
    const uint64_t addr = (uintptr_t)texture->mem;
    const pidx_ent *entry = pidx_find(&pool_index, addr, requirements->size);
    PoolRec *window = entry ? entry->buf : NULL;
    uint64_t original_offset = 0;
    if (window && window->lo <= addr) {
        if (window->kind == POOL_PHYS) {
            pool = window;
            original_offset = addr - window->lo;
        } else if (window->kind == POOL_VIRT) {
            const uint64_t rel = addr - window->lo, page = rel / NVN_VPOOL_PAGE;
            if (page < window->npages) {
                const VPage *first = &window->pt[page];
                pool = first->phys;
                original_offset = first->off + rel % NVN_VPOOL_PAGE;
                uint64_t through = first->off + NVN_VPOOL_PAGE;
                for (uint64_t i = page + 1; pool && through - original_offset < requirements->size; ++i) {
                    if (i == window->npages || window->pt[i].phys != pool || window->pt[i].off != through) {
                        pool = NULL;
                        break;
                    }
                    through += NVN_VPOOL_PAGE;
                }
            }
        }
    }
    VmaAllocationInfo actual = {0};
    if (pool && pool->alloc == selected->alloc && pool->buf == selected->buffer &&
        original_offset == selected->alloc_offset && pool->native_publication)
        vmaGetAllocationInfo(vk_ctx()->vma, pool->alloc, &actual);
    if (pool && (!actual.deviceMemory || original_offset > actual.size ||
                 requirements->size > actual.size - original_offset ||
                 original_offset > UINT64_MAX - actual.offset ||
                 requirements->size > UINT64_MAX - (actual.offset + original_offset) ||
                 actual.memoryType >= VK_MAX_MEMORY_TYPES ||
                 !(requirements->memoryTypeBits & (UINT32_C(1) << actual.memoryType))))
        pool = NULL;
    if (pool && (native_mapping_locked(texture, &mapping) != VK_NATIVE_MAP_OK ||
        requirements->size > mapping.interval.range.size || original_offset != mapping.interval.range.offset ||
        pool->placement_backing.id != mapping.interval.range.backing || pool->placement_memory != actual.deviceMemory ||
        pool->placement_offset != actual.offset || pool->placement_size != actual.size))
        mapping = (VkNativeMapping){0};
    if (pool) {
        const VkDeviceSize offset = actual.offset + selected->alloc_offset;
        if (offset % requirements->alignment ||
            vmaBindImageMemory2(vk_ctx()->vma, pool->alloc, selected->alloc_offset, image, NULL) != VK_SUCCESS) {
            plat_mutex_unlock_shared(&pool_lock);
            return 0;
        }
        placement = (VkNativePlacement){mapping, actual.deviceMemory, offset,
                                         requirements->size, requirements->alignment};
        const uint32_t prior = __atomic_fetch_add(&pool->native_refs, 1, __ATOMIC_RELAXED);
        if (!prior || prior == UINT32_MAX) rt_fatal("vk: invalid bound image allocation reference");
    }
    plat_mutex_unlock_shared(&pool_lock);
    if (!pool) return 0;

    // A logical rebind between these locks cannot change this actual already bound allocation.
    // Later original reads still revalidate the current mapping before joining this hold.
    native_image_lock();
    VkNativeImageHold *hold = native_image_register(image, 1);
    if (hold->pool_placement || hold->uses) rt_fatal("vk: duplicate bound image placement lifetime");
    hold->fact.placement = placement;
    hold->pool_placement = pool;
    hold->pool_next = pool->bound_images;
    pool->bound_images = hold;
    plat_rmutex_unlock(&cmd_lock);
    *out = placement;
    return 1;
}

void vk_native_image_begin(VkImage image) {
    native_image_lock();
    VkNativeImageHold *hold = native_image_register(image, 1);
    native_plane_forget(hold, 0);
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
        native_plane_forget(hold, 1);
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

static void native_image_retire_changed(VkNativeImageHold *hold, int before) {
    int after = vk_native_image_hold_retired(hold);
    if (before != after)
        for (VkNativeRetireWatch *watch = hold->retire_watches; watch; watch = watch->next)
            __atomic_fetch_add(watch->retired_count, after ? 1u : -1u, __ATOMIC_RELEASE);
}

void vk_native_image_table_disuse(VkImage image, int disused) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    if (hold && hold->table_selected) {
        int before = vk_native_image_hold_retired(hold);
        __atomic_store_n(&hold->table_disused, (unsigned)disused, __ATOMIC_RELEASE);
        native_image_retire_changed(hold, before);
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
        hold->storage_zero_seed = init == VK_NATIVE_INIT_ZERO_CLEAR && upload && !hold->pool_placement;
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
    if (hold) {
        hold->fact.last_effect = at;
        hold->storage_zero_seed = 0;
    }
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

VkNativeImageHold *vk_native_image_hold_selected_generation(VkImage image, uint64_t *generation) {
    if (generation) *generation = 0;
    if (!image) return NULL;
    native_image_lock();
    // The renderer has selected this live VkImage and view under the texture lock. Establish only
    // lifetime custody. An existing canonical placement and content epoch remain untouched.
    VkNativeImageHold *hold = native_image_register(image, 0);
    if (hold) {
        if (hold->uses == UINT_MAX) rt_fatal("vk: native image use count exhausted");
        hold->uses++;
        hold->table_selected = 1;
        if (generation) *generation = hold->fact.generation;
    }
    plat_rmutex_unlock(&cmd_lock);
    return hold;
}

VkNativeImageHold *vk_native_image_hold_selected(VkImage image) {
    return vk_native_image_hold_selected_generation(image, NULL);
}

int vk_native_image_hold_retired(const VkNativeImageHold *hold) {
    return hold && (__atomic_load_n(&hold->retired, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&hold->table_disused, __ATOMIC_ACQUIRE));
}

void vk_native_image_retire_watch(VkNativeImageHold *hold, VkNativeRetireWatch *watch, unsigned *retired_count) {
    native_image_lock();
    *watch = (VkNativeRetireWatch){.next = hold->retire_watches, .retired_count = retired_count};
    if (watch->next) watch->next->prev = watch;
    hold->retire_watches = watch;
    if (vk_native_image_hold_retired(hold)) __atomic_fetch_add(retired_count, 1u, __ATOMIC_RELEASE);
    plat_rmutex_unlock(&cmd_lock);
}

void vk_native_image_retire_unwatch(VkNativeImageHold *hold, VkNativeRetireWatch *watch) {
    native_image_lock();
    if (watch->next) watch->next->prev = watch->prev;
    if (watch->prev) watch->prev->next = watch->next;
    else hold->retire_watches = watch->next;
    if (vk_native_image_hold_retired(hold)) __atomic_fetch_sub(watch->retired_count, 1u, __ATOMIC_RELEASE);
    plat_rmutex_unlock(&cmd_lock);
}

int vk_native_physical_image_write(VkImage image, VkGpaNativeRange *range) {
    if (!image || !range) return 0;
    native_image_lock();
    const VkNativeImageHold *hold = *native_image_link(image);
    const VkNativePlacement *placement = hold && hold->uses && !__atomic_load_n(&hold->retired, __ATOMIC_ACQUIRE) ?
        &hold->fact.placement : NULL;
    const int known = placement && placement->memory && placement->size && placement->size <= UINT64_MAX - placement->offset;
    // The allocation envelope bounds every byte a selected optimal image view can affect.
    if (known) *range = (VkGpaNativeRange){placement->memory, placement->offset, placement->size, 0};
    plat_rmutex_unlock(&cmd_lock);
    return known;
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
        int before = vk_native_image_hold_retired(hold);
        __atomic_store_n(&hold->retired, 1, __ATOMIC_RELEASE);
        native_image_retire_changed(hold, before);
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
