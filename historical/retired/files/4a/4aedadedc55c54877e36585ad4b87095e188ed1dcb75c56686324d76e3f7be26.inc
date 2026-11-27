// The physical native holder carries the canonical registry owner as long as its image exists.
#include "vk_native_image_plane.h"

enum { VK_PLANE_SPAN_LIMIT = 65536, VK_PLANE_LOOKUP_BUCKETS = 128 };
static VkNativeImageHold *plane_lookup[VK_PLANE_LOOKUP_BUCKETS];
static uint32_t live_native_planes;
static uint64_t native_plane_epoch;

static VkNativeImageHold **plane_bucket(RcInterval interval) {
    const uint64_t key = interval.mapping ^ interval.range.backing ^ interval.range.offset;
    return &plane_lookup[(key ^ key >> 24 ^ key >> 47) & (VK_PLANE_LOOKUP_BUCKETS - 1)];
}

int vk_native_plane_read_possible(void) {
    return __atomic_load_n(&live_native_planes, __ATOMIC_ACQUIRE) != 0;
}

uint64_t vk_native_plane_dependency_epoch(void) {
    return __atomic_load_n(&native_plane_epoch, __ATOMIC_ACQUIRE);
}

static void native_plane_dependency_changed(void) {
    if (!__atomic_add_fetch(&native_plane_epoch, 1, __ATOMIC_RELEASE))
        rt_fatal("vk: native plane publication identity exhausted");
}

typedef struct {
    RcSourceRange *ranges;
    RcInterval mapped;
    uint32_t n, cap;
    int invalid;
    RcBudgetTicket charge;
} PlaneProjection;

static int plane_range_compare(const void *a, const void *b) {
    uint64_t low = ((const RcSourceRange *)a)->offset, high = ((const RcSourceRange *)b)->offset;
    return (low > high) - (low < high);
}

static void plane_range(void *context, uint64_t offset, uint64_t size) {
    PlaneProjection *p = context;
    if (p->invalid) return;
    if (!size || !p->mapped.mapping || offset > p->mapped.range.size || size > p->mapped.range.size - offset) {
        p->invalid = 1;
        return;
    }
    if (p->n == p->cap) { p->invalid = 1; return; }
    if (p->ranges) p->ranges[p->n] = (RcSourceRange){p->mapped.range.backing, p->mapped.range.offset + offset, size};
    p->n++;
}

static int plane_project(const tex_t *original, const VkTexImage *image, RcInterval mapped, PlaneProjection *p) {
    if (!mapped.mapping || !rc_range_valid(mapped.range) || (uintptr_t)original->mem != mapped.address ||
        original->L.size != mapped.range.size || image->addr != mapped.address ||
        image->type != VK_IMAGE_TYPE_2D || image->levels != 1 || image->layers != 1 || image->depth != 1 ||
        image->samples != 1 || image->skip || image->mirrored || image->bound || image->scale > 1 ||
        image->block_views || (image->aspect != VK_IMAGE_ASPECT_COLOR_BIT && image->aspect != VK_IMAGE_ASPECT_DEPTH_BIT) ||
        (uint32_t)original->d.width != image->width || (uint32_t)original->d.height != image->height ||
        original->d.levels != 1 || original->d.target != NVN_TEXTURE_TARGET_2D) return 0;
    p->mapped = mapped;
    p->cap = VK_PLANE_SPAN_LIMIT;
    if (nvn_texels_slice_ranges(&original->d, 0, 0, 0, plane_range, p) || p->invalid || !p->n) return 0;
    p->cap = p->n;
    p->n = 0;
    const size_t bytes = p->cap * (sizeof(RcSourceRange) + sizeof(RcInterval));
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = bytes;
    if (resource_core_budget_reserve(RC_BUDGET_TEXTURE, 0, &cost, &p->charge) != RC_ADMISSION_OK)
        return 0;
    p->ranges = malloc(bytes);
    if (!p->ranges) {
        resource_core_budget_cancel(&p->charge);
        return 0;
    }
    if (resource_core_budget_materialize(&p->charge, &cost) != RC_ADMISSION_OK)
        rt_fatal("vk: native plane projection lost its metadata allowance");
    if (nvn_texels_slice_ranges(&original->d, 0, 0, 0, plane_range, p) || p->invalid || !p->n) return 0;
    qsort(p->ranges, p->n, sizeof *p->ranges, plane_range_compare);
    uint32_t i = 0;
    for (uint32_t j = 1; j < p->n; j++) {
        RcSourceRange *active = &p->ranges[i], next = p->ranges[j];
        uint64_t end = active->offset + active->size;
        if (next.offset < end) return 0;
        if (next.offset == end) active->size += next.size;
        else p->ranges[++i] = next;
    }
    p->n = i + 1;
    return 1;
}

static void plane_projection_release(RcSourceRange *ranges, RcBudgetTicket *charge) {
    if (!ranges) return;
    free(ranges);
    if (resource_core_budget_retire(charge) != RC_ADMISSION_OK ||
        resource_core_budget_destroyed(charge) != RC_ADMISSION_OK)
        rt_fatal("vk: retiring native plane projection lost its ownership");
}

static void native_plane_forget(VkNativeImageHold *hold) {
    if (!hold->plane.owner.id) return;
    RcRegistry *registry = rc_registry_runtime();
    const uint64_t image = (uint64_t)(uintptr_t)hold->image;
    if (rc_registry_native_image_discard_superseded(registry, image, &hold->plane.owner, 1) != RC_REGISTRY_OK &&
        rc_registry_image_hold_release_extents(registry, &hold->plane.owner, 1, 0) != RC_REGISTRY_OK)
        rc_registry_fail_closed(registry);
    VkNativeImageHold **slot = plane_bucket(hold->plane.interval);
    while (*slot && *slot != hold) slot = &(*slot)->plane_next;
    if (*slot) {
        *slot = hold->plane_next;
        __atomic_sub_fetch(&live_native_planes, 1, __ATOMIC_RELEASE);
        native_plane_dependency_changed();
    }
    plane_projection_release(hold->plane_projection, &hold->plane_charge);
    hold->plane = (VkImagePlane){0};
    hold->plane_projection = NULL;
    hold->plane_demands = NULL;
    hold->plane_next = NULL;
    hold->plane_spans = 0;
}

int vk_native_plane_acquire(VkNativeImageHold *hold, const tex_t *original, const VkTexImage *image, VkImagePlane *out) {
    if (!hold || !original || !image) return 0;
    native_image_lock();
    const RcInterval mapped = hold->fact.placement.original.interval;
    const uint64_t topology = vk_native_effect_topology();
    int exact = hold->uses && hold->image == image->image && mapped.mapping;
    if (exact && !hold->plane.owner.id) {
        PlaneProjection p = {0};
        RcRegistry *registry = rc_registry_runtime();
        RcRegistryWrite owner = {0};
        uint64_t native = (uint64_t)(uintptr_t)hold->image;
        if (plane_project(original, image, mapped, &p) &&
            rc_registry_image_hold_begin_extents(registry, native, &mapped, 1, &owner) == RC_REGISTRY_OK) {
            RcRegistryNativeImageWrite possible = {{mapped, owner}, p.ranges, p.n};
            if (rc_registry_native_image_possible(registry, native, &possible, 1) == RC_REGISTRY_OK) {
                hold->plane = (VkImagePlane){.interval = mapped, .owner = owner, .recipe = *image,
                    .birth = hold->fact.generation, .topology = topology, .authored_format = original->d.format};
                hold->immutable_plane_recipe = *image;
                hold->plane_projection = p.ranges;
                hold->plane_demands = (RcInterval *)(p.ranges + p.cap);
                hold->plane_charge = p.charge;
                for (uint32_t i = 0; i < p.n; ++i)
                    hold->plane_demands[i] = (RcInterval){
                        mapped.address + p.ranges[i].offset - mapped.range.offset, mapped.mapping, p.ranges[i]};
                hold->plane_spans = p.n;
                VkNativeImageHold **slot = plane_bucket(mapped);
                hold->plane_next = *slot;
                *slot = hold;
                __atomic_add_fetch(&live_native_planes, 1, __ATOMIC_RELEASE);
                p.ranges = NULL;
            } else if (rc_registry_native_image_discard_superseded(registry, native, &owner, 1) != RC_REGISTRY_OK)
                rc_registry_fail_closed(registry);
        }
        plane_projection_release(p.ranges, &p.charge);
    }
    exact = exact && hold->plane.owner.id && hold->plane.topology == topology &&
        hold->plane.recipe.format == image->format && hold->plane.recipe.width == image->width &&
        hold->plane.recipe.height == image->height && hold->plane.recipe.aspect == image->aspect;
    if (exact) *out = hold->plane;
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

const VkTexImage *vk_native_plane_recipe(VkNativeImageHold *hold, const VkImagePlane *plane) {
    if (!hold) return NULL;
    native_image_lock();
    const VkTexImage *recipe = hold->uses && hold->fact.generation == plane->birth &&
        hold->plane.owner.id == plane->owner.id ? &hold->immutable_plane_recipe : NULL;
    plat_rmutex_unlock(&cmd_lock);
    return recipe;
}

VkPlaneLoadHint vk_native_plane_load_hint(const VkTexImage *image) {
    if (!image || !image->image) return VK_PLANE_LOAD_UNAVAILABLE;
    native_image_lock();
    const VkNativeImageHold *hold = *native_image_link(image->image);
    VkPlaneLoadHint hint = VK_PLANE_LOAD_UNAVAILABLE;
    if (hold && image == &hold->immutable_plane_recipe) hint = VK_PLANE_LOAD_PRESELECTED;
    else if (hold && hold->plane.owner.id && rc_registry_position_valid(hold->plane.output)) hint = VK_PLANE_LOAD_CACHED;
    plat_rmutex_unlock(&cmd_lock);
    return hint;
}

int vk_native_plane_has_recipe(const VkTexImage *image) {
    return vk_native_plane_load_hint(image) == VK_PLANE_LOAD_PRESELECTED;
}

void vk_native_plane_load_issued(const VkImagePlane *selected, VkImageView view, VkImageLayout layout, RcRegistryPosition at,
                                 int cached) {
    if (!view || !selected->owner.id || !rc_registry_position_valid(at) || !rt_knob("NATIVE_CUSTODY_LOG", "0")) return;
    const VkImagePlane plane = *selected;
    const VkTexImage *image = &plane.recipe;
    static uint64_t reported[2][2];
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    const unsigned index = image->aspect == VK_IMAGE_ASPECT_DEPTH_BIT;
    const uint64_t window = frame / 120 + 1;
    if (__atomic_exchange_n(&reported[index][!!cached], window, __ATOMIC_RELAXED) == window) return;
    rt_log("resource-core image-plane load-issued scene=%llu ordinal=%llu producer_scene=%llu producer_ordinal=%llu "
           "producer_part=%llu owner=%llu birth=%llu image=%#llx view=%#llx format=%u layout=%u mapping=%llu backing=%llu frame=%llu path=%s",
           (unsigned long long)at.scene, (unsigned long long)at.ordinal, (unsigned long long)plane.output.scene,
           (unsigned long long)plane.output.ordinal, (unsigned long long)plane.batch, (unsigned long long)plane.owner.id,
           (unsigned long long)plane.birth, (unsigned long long)(uintptr_t)image->image, (unsigned long long)(uintptr_t)view,
           image->format, (unsigned)layout, (unsigned long long)plane.interval.mapping,
           (unsigned long long)plane.interval.range.backing, (unsigned long long)frame, cached ? "cached-target" : "preselected");
}

static int native_plane_lookup(const VkNativeMapping *mapped, int authored_format, RcRegistryPosition read,
                               VkImagePlane *out, int prove) {
    if (!rc_registry_position_valid(read) || !mapped->interval.mapping || !vk_native_plane_read_possible()) return 0;
    native_image_lock();
    int found = 0;
    uint64_t topology = vk_native_effect_topology();
    for (const VkNativeImageHold *hold = *plane_bucket(mapped->interval); hold; hold = hold->plane_next) {
        const VkImagePlane *plane = &hold->plane;
        if (!rc_registry_position_valid(plane->output) || plane->topology != topology ||
            plane->authored_format != authored_format ||
            !vk_native_mapping_equal(&hold->fact.placement.original, mapped) ||
            rc_registry_position_compare(plane->output, read) >= 0) continue;
        if (prove && !rc_registry_native_image_resident_covers(rc_registry_runtime(), (uint64_t)(uintptr_t)hold->image,
                &plane->owner, 1, hold->plane_demands, hold->plane_spans, read)) continue;
        if (found) { found = !prove; break; }
        *out = *plane;
        found = 1;
    }
    plat_rmutex_unlock(&cmd_lock);
    return found;
}

int vk_native_plane_find(const VkNativeMapping *mapped, int authored_format, RcRegistryPosition read,
                         VkImagePlane *out) {
    return native_plane_lookup(mapped, authored_format, read, out, 1);
}

int vk_native_plane_dependency(const VkNativeMapping *mapped, int authored_format, RcRegistryPosition read,
                               VkImagePlane *out) {
    return native_plane_lookup(mapped, authored_format, read, out, 0);
}

int vk_native_plane_write(const VkImagePlaneWrite *write) {
    VkNativeImageHold *hold = write->native;
    native_image_lock();
    const VkImagePlane *p = &hold->plane;
    const uint64_t native = (uint64_t)(uintptr_t)hold->image;
    int current = hold->uses && p->owner.id == write->plane.owner.id &&
        p->birth == write->plane.birth && p->topology == vk_native_effect_topology();
    if (current) {
        resource_effects_image_written_interval(native, p->interval);
        resource_effects_image_owned_interval(native, p->interval, p->owner);
        if (write->preserves)
            current = resource_effects_image_preserved_intervals(native, &p->interval, &p->owner, 1, write->output, 0);
        else {
            RcRegistryNativeImageWrite full = {{p->interval, p->owner}, hold->plane_projection, hold->plane_spans};
            current = resource_effects_image_emitted_intervals(native, &p->interval, &p->owner, 1, write->output, 1) &&
                rc_registry_native_image_write_fragments(rc_registry_runtime(), native, &full, 1, write->output) == RC_REGISTRY_OK;
        }
    }
    if (current) {
        hold->plane.output = write->output;
        hold->plane.batch = write->batch;
        hold->plane.completed = 0;
        native_plane_dependency_changed();
    } else if (p->owner.id) {
        if (rc_registry_position_valid(hold->plane.output)) native_plane_dependency_changed();
        hold->plane.output = (RcRegistryPosition){0};
        rc_registry_image_hold_unordered(rc_registry_runtime(), native, &p->owner, 1);
    }
    plat_rmutex_unlock(&cmd_lock);
    return current;
}

void vk_native_plane_finish(VkNativeImageHold *hold, uint64_t batch, int handed) {
    native_image_lock();
    if (hold->plane.batch == batch) {
        if (handed) hold->plane.completed = 1;
        else {
            if (rc_registry_position_valid(hold->plane.output)) native_plane_dependency_changed();
            hold->plane.output = (RcRegistryPosition){0};
            rc_registry_image_hold_unordered(rc_registry_runtime(), (uint64_t)(uintptr_t)hold->image, &hold->plane.owner, 1);
        }
    }
    plat_rmutex_unlock(&cmd_lock);
}

void vk_native_plane_revoke(VkImage image) {
    if (!image || !vk_native_plane_read_possible()) return;
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    if (hold && hold->plane.owner.id) {
        if (rc_registry_position_valid(hold->plane.output)) native_plane_dependency_changed();
        hold->plane.output = (RcRegistryPosition){0};
        rc_registry_image_hold_unordered(rc_registry_runtime(), (uint64_t)(uintptr_t)image, &hold->plane.owner, 1);
    }
    plat_rmutex_unlock(&cmd_lock);
}
