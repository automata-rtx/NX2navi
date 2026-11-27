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

typedef struct { VkImagePlane seed; RcRegistryPosition output; int done; } AttachmentPlaneWatch;
static AttachmentPlaneWatch plane_watch[2];
static int plane_watch_enabled = -1;
static unsigned plane_watch_pending;

static int native_plane_watch_on(void) {
    int enabled = __atomic_load_n(&plane_watch_enabled, __ATOMIC_RELAXED);
    if (enabled < 0) {
        enabled = rt_knob("IMAGE_PLANE_WATCH", "0") != 0;
        __atomic_store_n(&plane_watch_enabled, enabled, __ATOMIC_RELAXED);
    }
    return enabled;
}

void vk_native_plane_watch_seed(const VkImagePlaneWrite *write, unsigned opcode) {
    if (write->preserves || (opcode != OP_CLEAR_COLOR && opcode != OP_CLEAR_DS) || !native_plane_watch_on()) return;
    const int64_t world = frame_step_world_us();
    if (world < 0) return;
    const unsigned slot = opcode == OP_CLEAR_DS;
    native_image_lock();
    AttachmentPlaneWatch *watch = &plane_watch[slot];
    if (!watch->seed.birth) {
        *watch = (AttachmentPlaneWatch){write->plane, write->output, 0};
        __atomic_or_fetch(&plane_watch_pending, 1u << slot, __ATOMIC_RELEASE);
        const RcInterval extent = write->plane.interval;
        rt_log("resource-core image-plane-watch seed watch=%u world_us=%lld scene=%llu ordinal=%llu part=%llu "
               "image=%#llx birth=%llu owner=%llu format=%u address=%#llx mapping=%llu backing=%llu offset=%#llx bytes=%#llx command=%#llx",
               slot + 1, (long long)world, (unsigned long long)write->output.scene, (unsigned long long)write->output.ordinal,
               (unsigned long long)write->batch, (unsigned long long)(uintptr_t)write->plane.recipe.image,
               (unsigned long long)write->plane.birth, (unsigned long long)write->plane.owner.id, write->plane.recipe.format,
               (unsigned long long)extent.address, (unsigned long long)extent.mapping, (unsigned long long)extent.range.backing,
               (unsigned long long)extent.range.offset, (unsigned long long)extent.range.size,
               (unsigned long long)vk_exec_recording_command());
    }
    plat_rmutex_unlock(&cmd_lock);
}

unsigned vk_native_plane_watch_target(uint64_t address, VkImage image, RcRegistryPosition at) {
    if (!__atomic_load_n(&plane_watch_pending, __ATOMIC_ACQUIRE)) return 0;
    unsigned selected = 0;
    native_image_lock();
    for (unsigned i = 0; !selected && i < 2; i++) {
        const AttachmentPlaneWatch *watch = &plane_watch[i];
        if (!watch->done && watch->seed.birth && rc_registry_position_compare(watch->output, at) < 0 &&
            (watch->seed.interval.address == address || watch->seed.recipe.image == image)) selected = i + 1;
    }
    plat_rmutex_unlock(&cmd_lock);
    return selected;
}

void vk_native_plane_watch_load(unsigned slot, RcRegistryPosition at, uint64_t serial, VkImage image, VkImageView view,
                                const VkPlaneLoadDiagnosis *diagnosis) {
    if (!slot || slot > 2 || !view) return;
    native_image_lock();
    AttachmentPlaneWatch *watch = &plane_watch[slot - 1];
    if (!watch->done) {
        const RcRegistryNativeImageFailure *failure = &diagnosis->failure;
        const RcInterval current = diagnosis->current;
        const VkNativeImageHold *selected = *native_image_link(image);
        watch->done = 1;
        __atomic_and_fetch(&plane_watch_pending, ~(1u << (slot - 1)), __ATOMIC_RELEASE);
        rt_log("resource-core image-plane-watch load watch=%u scene=%llu ordinal=%llu serial=%llu image=%#llx view=%#llx "
               "birth=%llu same_birth=%d result=%s mapping=%llu backing=%llu offset=%#llx bytes=%#llx "
               "gate=%u cause=%u writer_kind=%u writer_state=%u guard_reason=%u blocker=%llu "
               "block_scene=%llu block_ordinal=%llu block_backing=%llu block_offset=%#llx block_bytes=%#llx "
               "read_part=%llu read_command=%#llx block_part=%llu block_command=%#llx earlier_opaque=%llu earlier_scene=%llu earlier_ordinal=%llu "
               "authored_format=%u has_view=%d view_flags=%u view_format=%u view_target=%u view_levels=%u,%u view_layers=%u,%u "
               "actual_format=%u aspect=%u type=%u level=%u layer=%u layers=%u samples=%u",
               slot, (unsigned long long)at.scene, (unsigned long long)at.ordinal, (unsigned long long)serial,
               (unsigned long long)(uintptr_t)image, (unsigned long long)(uintptr_t)view,
               (unsigned long long)(selected ? selected->fact.generation : 0),
               selected && selected->fact.generation == watch->seed.birth, diagnosis->reason ? diagnosis->reason : "unknown",
               (unsigned long long)current.mapping, (unsigned long long)current.range.backing,
               (unsigned long long)current.range.offset, (unsigned long long)current.range.size,
               failure->gate, failure->cause, failure->writer_kind, failure->writer_state, failure->guard_reason,
               (unsigned long long)failure->blocker.id,
               (unsigned long long)failure->blocking_output.scene, (unsigned long long)failure->blocking_output.ordinal,
               (unsigned long long)failure->blocking_interval.range.backing, (unsigned long long)failure->blocking_interval.range.offset,
               (unsigned long long)failure->blocking_interval.range.size,
               (unsigned long long)diagnosis->recording.part, (unsigned long long)diagnosis->recording.command,
               (unsigned long long)failure->blocking_recording.part, (unsigned long long)failure->blocking_recording.command,
               (unsigned long long)failure->earlier_opaque.id,
               (unsigned long long)failure->earlier_opaque_position.scene, (unsigned long long)failure->earlier_opaque_position.ordinal,
               (unsigned)diagnosis->authored_format, diagnosis->has_view,
               (unsigned)(diagnosis->authored_view.set_format | diagnosis->authored_view.set_target << 1 |
                          diagnosis->authored_view.set_levels << 2 | diagnosis->authored_view.set_layers << 3),
               (unsigned)diagnosis->authored_view.format, (unsigned)diagnosis->authored_view.target,
               (unsigned)diagnosis->authored_view.base_level, (unsigned)diagnosis->authored_view.nlevels,
               (unsigned)diagnosis->authored_view.min_layer, (unsigned)diagnosis->authored_view.nlayers,
               diagnosis->actual_format, diagnosis->actual_aspect, diagnosis->actual_type,
               diagnosis->actual_level, diagnosis->actual_layer, diagnosis->actual_layers, diagnosis->actual_samples);
    }
    plat_rmutex_unlock(&cmd_lock);
}

static void native_plane_watch_lost(const VkImagePlane *plane, const char *reason) {
    if (!plane->birth || !__atomic_load_n(&plane_watch_pending, __ATOMIC_ACQUIRE)) return;
    for (unsigned i = 0; i < 2; i++) {
        AttachmentPlaneWatch *watch = &plane_watch[i];
        if (!watch->done && watch->seed.birth == plane->birth) {
            watch->done = 1;
            __atomic_and_fetch(&plane_watch_pending, ~(1u << i), __ATOMIC_RELEASE);
            const RcRegistryPosition at = vk_exec_resource_position();
            rt_log("resource-core image-plane-watch end watch=%u birth=%llu scene=%llu ordinal=%llu result=%s",
                   i + 1, (unsigned long long)plane->birth, (unsigned long long)at.scene,
                   (unsigned long long)at.ordinal, reason);
        }
    }
}

void vk_native_plane_watch_finish(void) {
    if (!native_plane_watch_on()) return;
    native_image_lock();
    for (unsigned i = 0; i < 2; i++) {
        const AttachmentPlaneWatch *watch = &plane_watch[i];
        if (!watch->done)
            rt_log("resource-core image-plane-watch end watch=%u birth=%llu result=%s",
                   i + 1, (unsigned long long)watch->seed.birth, watch->seed.birth ? "no-following-load" : "no-world-seed");
    }
    plat_rmutex_unlock(&cmd_lock);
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

#include "placed_lifecycle_observer.inc"

static void native_plane_metadata_release(VkNativeImageHold *hold) {
    if (hold->storage_prepaid && rt_knob("COMPUTE_STORAGE_TRACE", "0"))
        rt_log("resource-core compute-storage prepaid released image=%p birth=%llu spans=%u",
               (void *)hold->image, (unsigned long long)hold->fact.generation, hold->plane_spans);
    plane_projection_release(hold->plane_projection, &hold->plane_charge);
    hold->plane_projection = NULL;
    hold->plane_demands = NULL;
    hold->plane_spans = 0;
    memset(&hold->plane_charge, 0, sizeof hold->plane_charge);
    hold->storage_prepaid = 0;
}

static void native_plane_forget(VkNativeImageHold *hold, int replaced) {
    hold->storage_zero_seed = 0;
    free(hold->storage_undo);
    hold->storage_undo = NULL;
    if (!hold->plane.owner.id) {
        if (replaced && hold->storage_prepaid) native_plane_metadata_release(hold);
        return;
    }
    placed_lifecycle_lost(hold, NULL, "retire", (RcRegistryPosition){0}, 0);
    native_plane_watch_lost(&hold->plane, "plane-retired-before-load");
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
    const int keeps_geometry = !replaced && hold->storage_prepaid;
    const unsigned authored_format = keeps_geometry ? hold->plane.authored_format : 0;
    if (keeps_geometry) hold->storage_prepaid = COMPUTE_PROJECTION_PENDING;
    else native_plane_metadata_release(hold);
    hold->plane = (VkImagePlane){.authored_format = authored_format};
    hold->storage_output = (RcRegistryPosition){0};
    hold->plane_next = NULL;
}

static int native_plane_register_memory(const VkNativeImageHold *hold, RcRegistryWrite owner) {
    const VkNativePlacement *p = &hold->fact.placement;
    const uint64_t image = (uint64_t)(uintptr_t)hold->image;
    return rc_registry_image_memory(rc_registry_runtime(), (RcRegistryImageBinding){image, owner},
        (RcRegistryImageMemory){(uint64_t)(uintptr_t)p->memory, p->offset, p->size,
                                vk_ctx()->props.limits.bufferImageGranularity});
}

static void native_plane_metadata_take(VkNativeImageHold *hold, PlaneProjection *projection) {
    const RcInterval mapped = projection->mapped;
    hold->plane_projection = projection->ranges;
    hold->plane_demands = (RcInterval *)(projection->ranges + projection->cap);
    hold->plane_charge = projection->charge;
    for (uint32_t i = 0; i < projection->n; ++i)
        hold->plane_demands[i] = (RcInterval){mapped.address + projection->ranges[i].offset - mapped.range.offset,
                                               mapped.mapping, projection->ranges[i]};
    hold->plane_spans = projection->n;
    projection->ranges = NULL;
}

// A whole 3D descriptor has one exact native recipe. Its backing footprint bounds hazards only.
// The footprint does not describe any mapping from its optimal-tiled texels to guest bytes.
static int storage_volume_footprint(const tex_t *original, const VkTexImage *image, RcInterval mapped,
                                   PlaneProjection *out) {
    if (!mapped.mapping || !rc_range_valid(mapped.range) || (uintptr_t)original->mem != mapped.address ||
        original->L.size != mapped.range.size || image->addr != mapped.address ||
        original->d.target != NVN_TEXTURE_TARGET_3D || image->type != VK_IMAGE_TYPE_3D ||
        image->levels != 1 || image->layers != 1 || image->samples != 1 || image->bound ||
        (uint32_t)original->d.depth != image->depth) return 0;
    const size_t bytes = sizeof(RcSourceRange) + sizeof(RcInterval);
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = bytes;
    if (resource_core_budget_reserve(RC_BUDGET_TEXTURE, 0, &cost, &out->charge) != RC_ADMISSION_OK) return 0;
    out->ranges = malloc(bytes);
    if (!out->ranges) {
        resource_core_budget_cancel(&out->charge);
        return 0;
    }
    if (resource_core_budget_materialize(&out->charge, &cost) != RC_ADMISSION_OK)
        rt_fatal("vk: storage volume lost its metadata allowance");
    *out->ranges = mapped.range;
    out->mapped = mapped;
    out->n = out->cap = 1;
    return 1;
}

void vk_native_compute_storage_provision(const tex_t *original, const VkTexImage *image) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image->image);
    if (hold && !hold->retired && !hold->pool_placement && !hold->plane.owner.id && !hold->storage_prepaid) {
        PlaneProjection projection = {0};
        const RcInterval mapped = hold->fact.placement.original.interval;
        const int projected = image->type == VK_IMAGE_TYPE_3D ?
            storage_volume_footprint(original, image, mapped, &projection) :
            plane_project(original, image, mapped, &projection);
        if (projected) {
            native_plane_metadata_take(hold, &projection);
            hold->immutable_plane_recipe = *image;
            hold->plane.authored_format = original->d.format;
            hold->storage_prepaid = COMPUTE_PROJECTION_PENDING;
            if (rt_knob("COMPUTE_STORAGE_TRACE", "0"))
                rt_log("resource-core compute-storage prepaid admitted image=%p birth=%llu spans=%u",
                       (void *)image->image, (unsigned long long)hold->fact.generation, hold->plane_spans);
        }
        plane_projection_release(projection.ranges, &projection.charge);
    }
    plat_rmutex_unlock(&cmd_lock);
}

static int native_plane_acquire(VkNativeImageHold *hold, const tex_t *original, const VkTexImage *image,
                               int storage, VkImagePlane *out) {
    if (!hold || !original || !image) return 0;
    native_image_lock();
    const RcInterval mapped = hold->fact.placement.original.interval;
    const uint64_t topology = vk_native_effect_topology();
    const int require_prepaid = storage && !hold->pool_placement;
    int exact = hold->uses && hold->image == image->image && mapped.mapping;
    if (exact && !hold->plane.owner.id) {
        PlaneProjection p = {0};
        RcRegistry *registry = rc_registry_runtime();
        RcRegistryWrite owner = {0};
        uint64_t native = (uint64_t)(uintptr_t)hold->image;
        const VkTexImage *prepaid = &hold->immutable_plane_recipe;
        const int reserved = hold->storage_prepaid == COMPUTE_PROJECTION_PENDING && prepaid->image == image->image &&
            (storage || image->type == VK_IMAGE_TYPE_2D) && prepaid->type == image->type &&
            prepaid->format == image->format && prepaid->width == image->width && prepaid->height == image->height &&
            prepaid->depth == image->depth && prepaid->aspect == image->aspect &&
            original->d.format == hold->plane.authored_format && (uintptr_t)original->mem == mapped.address &&
            original->L.size == mapped.range.size;
        if ((reserved || (!hold->storage_prepaid && !require_prepaid && plane_project(original, image, mapped, &p))) &&
            rc_registry_image_hold_begin_extents(registry, native, &mapped, 1, &owner) == RC_REGISTRY_OK) {
            RcRegistryNativeImageWrite possible = {{mapped, owner}, reserved ? hold->plane_projection : p.ranges,
                                                                     reserved ? hold->plane_spans : p.n};
            if (rc_registry_native_image_possible(registry, native, &possible, 1) == RC_REGISTRY_OK) {
                hold->plane = (VkImagePlane){.interval = mapped, .owner = owner, .recipe = *image,
                    .birth = hold->fact.generation, .topology = topology, .authored_format = original->d.format};
                hold->immutable_plane_recipe = *image;
                native_plane_register_memory(hold, owner);
                if (reserved) {
                    hold->storage_prepaid = COMPUTE_PROJECTION_OWNED;
                    if (rt_knob("COMPUTE_STORAGE_TRACE", "0"))
                        rt_log("resource-core compute-storage prepaid bound image=%p birth=%llu owner=%llu",
                               (void *)image->image, (unsigned long long)hold->plane.birth, (unsigned long long)owner.id);
                } else native_plane_metadata_take(hold, &p);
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
    // The storage caller acquired this hold with the current exact mapping. This independent image
    // can own the original descriptor without advertising a current guest-byte projection.
    const int independent_storage = require_prepaid && !hold->pool_placement &&
        hold->storage_prepaid == COMPUTE_PROJECTION_OWNED;
    exact = exact && hold->plane.owner.id && (independent_storage || hold->plane.topology == topology) &&
        hold->plane.recipe.format == image->format && hold->plane.recipe.width == image->width &&
        hold->plane.recipe.height == image->height && hold->plane.recipe.depth == image->depth &&
        hold->plane.recipe.type == image->type && hold->plane.recipe.aspect == image->aspect;
    if (exact) *out = hold->plane;
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

int vk_native_plane_acquire(VkNativeImageHold *hold, const tex_t *original, const VkTexImage *image, VkImagePlane *out) {
    return native_plane_acquire(hold, original, image, 0, out);
}

int vk_native_compute_storage_plane_acquire(VkNativeImageHold *hold, const tex_t *original,
                                            const VkTexImage *image, VkImagePlane *out) {
    return native_plane_acquire(hold, original, image, 1, out);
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
    else if (hold && hold->plane.owner.id) hint = VK_PLANE_LOAD_CACHED;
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
                               VkImagePlane *out, int prove, RcRegistryNativeRecording recording,
                               RcRegistryNativeImageFailure *failure) {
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
        const RcRegistryNativeImageOrder *order = NULL;
        if (recording.part && recording.command && plane->initialization.recording.part == recording.part &&
            plane->initialization.recording.command == recording.command) order = &plane->initialization;
        if (prove && !rc_registry_native_image_resident_covers_ordered(rc_registry_runtime(), (uint64_t)(uintptr_t)hold->image,
                &plane->owner, 1, hold->plane_demands, hold->plane_spans, read, order, failure)) continue;
        if (found) { found = !prove; break; }
        *out = *plane;
        found = 1;
    }
    plat_rmutex_unlock(&cmd_lock);
    return found;
}

int vk_native_plane_find(const VkNativeMapping *mapped, int authored_format, RcRegistryPosition read,
                         VkImagePlane *out) {
    return native_plane_lookup(mapped, authored_format, read, out, 1, (RcRegistryNativeRecording){0}, NULL);
}

int vk_native_plane_find_checked(const VkNativeMapping *mapped, int authored_format, RcRegistryPosition read,
                                 RcRegistryNativeRecording recording, VkImagePlane *out, RcRegistryNativeImageFailure *failure) {
    return native_plane_lookup(mapped, authored_format, read, out, 1, recording, failure);
}

int vk_native_plane_dependency(const VkNativeMapping *mapped, int authored_format, RcRegistryPosition read,
                               VkImagePlane *out) {
    return native_plane_lookup(mapped, authored_format, read, out, 0, (RcRegistryNativeRecording){0}, NULL);
}

static int placed_plane_shape(const tex_t *texture, const VkTexImage *image) {
    return texture && image && image->bound && !image->mirrored && !image->gone && !image->skip &&
        !image->block_views && image->scale <= 1 && image->type == VK_IMAGE_TYPE_2D &&
        image->levels == 1 && image->layers == 1 && image->depth == 1 && image->samples == 1 &&
        (image->aspect == VK_IMAGE_ASPECT_COLOR_BIT || image->aspect == VK_IMAGE_ASPECT_DEPTH_BIT) &&
        texture->d.target == NVN_TEXTURE_TARGET_2D && texture->d.levels == 1 &&
        (uint32_t)texture->d.width == image->width && (uint32_t)texture->d.height == image->height;
}

int vk_native_placed_plane_prepare(VkNativeImageHold *hold, const tex_t *texture, const VkTexImage *image,
                                   VkImagePlane *out) {
    if (!hold || !placed_plane_shape(texture, image)) return 0;
    native_image_lock();
    const VkNativePlacement *placement = &hold->fact.placement;
    const RcInterval interval = placement->original.interval;
    const uint64_t identity = (uint64_t)(uintptr_t)hold->image;
    int exact = hold->pool_placement && hold->uses && hold->image == image->image &&
        placement->memory && placement->size && placement->size <= interval.range.size &&
        interval.address == image->addr && interval.address == (uintptr_t)texture->mem &&
        texture->L.size == interval.range.size && rc_range_valid(interval.range);
    if (exact && !hold->plane.owner.id) {
        RcRegistryWrite owner = {0};
        exact = rc_registry_image_hold_begin_extents(rc_registry_runtime(), identity, &interval, 1, &owner)
            == RC_REGISTRY_OK;
        if (exact && !native_plane_register_memory(hold, owner)) {
            if (rc_registry_image_hold_release_extents(rc_registry_runtime(), &owner, 1, 0) != RC_REGISTRY_OK)
                rc_registry_fail_closed(rc_registry_runtime());
            exact = 0;
        }
        if (exact) {
            hold->plane = (VkImagePlane){.interval = interval, .owner = owner, .recipe = *image,
                .authored_format = texture->d.format, .birth = hold->fact.generation};
            hold->immutable_plane_recipe = *image;
        }
    }
    if (exact && hold->plane.birth == hold->fact.generation && hold->plane.owner.id &&
        hold->plane.recipe.format == image->format && hold->plane.recipe.aspect == image->aspect &&
        hold->plane.recipe.width == image->width && hold->plane.recipe.height == image->height)
        *out = hold->plane;
    else exact = 0;
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

static int placed_overlap(const VkNativePlacement *a, const VkNativePlacement *b) {
    return a->size && b->size && a->memory == b->memory &&
        a->offset < b->offset + b->size && b->offset < a->offset + a->size;
}

int vk_native_transfer_custody_pair(VkNativeImageHold *destination, const VkTexImage *dst,
        const VkImagePlane *src, VkTransferCustodyPair *out) {
    if (!destination || !dst || !src || !out || !src->recipe.image || src->recipe.image == dst->image) return 0;
    native_image_lock();
    const VkNativeImageHold *source = *native_image_link(src->recipe.image);
    int exact = source && source->uses && destination->uses && source->pool_placement &&
        source->fact.generation == src->birth && source->plane.owner.id == src->owner.id &&
        destination->image == dst->image && destination->fact.generation && !destination->retired;
    if (exact) {
        const VkNativePlacement *a = &source->fact.placement, *b = &destination->fact.placement;
        exact = a->memory && b->memory && a->size && b->size && a->size <= UINT64_MAX - a->offset &&
            b->size <= UINT64_MAX - b->offset && !placed_overlap(a, b);
        if (exact) {
            *out = (VkTransferCustodyPair){.destination = *dst, .plane = destination->plane,
                .source_memory = a->memory, .destination_memory = b->memory, .source_offset = a->offset,
                .source_bytes = a->size, .destination_offset = b->offset, .destination_bytes = b->size};
            out->plane.birth = destination->fact.generation;
            out->plane.interval = b->original.interval;
        }
    }
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

int vk_native_placed_overlap(VkImage src, VkImage dst) {
    if (!src || !dst || src == dst) return 0;
    native_image_lock();
    const VkNativeImageHold *a = *native_image_link(src), *b = *native_image_link(dst);
    const int overlaps = a && b && a->pool_placement && b->pool_placement &&
        placed_overlap(&a->fact.placement, &b->fact.placement);
    plat_rmutex_unlock(&cmd_lock);
    return overlaps;
}

static void placed_peer_invalidate(VkNativeImageHold *peer, const VkNativeImageHold *writer, const char *reason,
                                   RcRegistryPosition at, uint64_t part) {
    const RcRegistryImageBinding binding = {(uint64_t)(uintptr_t)peer->image, peer->plane.owner};
    placed_lifecycle_lost(peer, writer, peer == writer ? reason : "physical-alias-write", at, part);
    rc_registry_native_attachment_discard(rc_registry_runtime(), binding);
    rc_registry_image_hold_unordered(rc_registry_runtime(), binding.image, &peer->plane.owner, 1);
    peer->plane.output = (RcRegistryPosition){0};
    peer->plane.initialization = (RcRegistryNativeImageOrder){0};
    peer->placed_layout = (VkPlacedLayout){0};
    peer->placed_frontier = (RcRegistryOpaqueFrontier){0};
}

enum { PLACED_PEER_CACHE_SLOTS = 1024, PLACED_PEER_INLINE = 8, PLACED_PEER_LIMIT = 256 };
typedef struct {
    uint64_t birth, revision;
    VkNativeImageHold *small[PLACED_PEER_INLINE];
    VkNativeImageHold **large;
    uint32_t count, links, capacity;
    int complete;
} PlacedPeerCache;
static PlacedPeerCache placed_peer_cache[PLACED_PEER_CACHE_SLOTS];    // cmd_lock

static int placed_peer_append(PlacedPeerCache *cache, VkNativeImageHold *peer) {
    if (cache->count < PLACED_PEER_INLINE) {
        cache->small[cache->count++] = peer;
        return 1;
    }
    const uint32_t index = cache->count - PLACED_PEER_INLINE;
    if (index == PLACED_PEER_LIMIT - PLACED_PEER_INLINE) return 0;
    if (index == cache->capacity) {
        uint32_t capacity = cache->capacity ? cache->capacity * 2 : PLACED_PEER_INLINE;
        if (capacity > PLACED_PEER_LIMIT - PLACED_PEER_INLINE)
            capacity = PLACED_PEER_LIMIT - PLACED_PEER_INLINE;
        VkNativeImageHold **large = realloc(cache->large, capacity * sizeof *large);
        if (!large) return 0;
        cache->large = large;
        cache->capacity = capacity;
    }
    cache->large[index] = peer;
    ++cache->count;
    return 1;
}

static void placed_peer_report(int hit, uint32_t avoided, int overflow, int include_self, uint32_t peers) {
    if (!route_cadence_on) return;
    static uint64_t checked, hits, links, overflowed, self_checks, self_hits, wide_hits, reported;
    static uint32_t largest;
    ++checked;
    hits += hit;
    links += avoided;
    overflowed += overflow;
    self_checks += include_self;
    self_hits += include_self && hit;
    wide_hits += hit && peers > PLACED_PEER_INLINE;
    if (peers > largest) largest = peers;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (reported == frame / 120 + 1) return;
    reported = frame / 120 + 1;
    rt_log("resource-core placed peers frame=%llu checks=%llu hits=%llu skipped_links=%llu overflow=%llu "
           "self_checks=%llu self_hits=%llu wide_hits=%llu max_cached_peers=%u",
        (unsigned long long)frame, (unsigned long long)checked, (unsigned long long)hits,
        (unsigned long long)links, (unsigned long long)overflowed, (unsigned long long)self_checks,
        (unsigned long long)self_hits, (unsigned long long)wide_hits, largest);
}

static void placed_overlap_written(const VkNativeImageHold *writer, int include_self, const char *reason,
                                   RcRegistryPosition at, uint64_t part) {
    const VkNativePlacement *actual = &writer->fact.placement;
    PoolRec *pool = writer->pool_placement;
    const uint64_t birth = writer->fact.generation, revision = pool->bound_images_revision;
    if (birth && revision && revision != UINT64_MAX) {
        PlacedPeerCache *cache = &placed_peer_cache[birth % PLACED_PEER_CACHE_SLOTS];
        const int current = cache->birth == birth && cache->revision == revision;
        if (current && cache->complete) {
            placed_peer_report(1, cache->links - cache->count, 0, include_self, cache->count);
            for (uint32_t i = 0; i < cache->count; ++i) {
                VkNativeImageHold *peer = i < PLACED_PEER_INLINE
                    ? cache->small[i] : cache->large[i - PLACED_PEER_INLINE];
                if ((include_self || peer != writer) && peer->plane.owner.id)
                    placed_peer_invalidate(peer, writer, reason, at, part);
            }
            return;
        }
        if (!current) {
            cache->birth = birth;
            cache->revision = revision;
            cache->count = cache->links = 0;
            cache->complete = 1;
            for (VkNativeImageHold *peer = pool->bound_images; peer; peer = peer->pool_next) {
                ++cache->links;
                if (!placed_overlap(actual, &peer->fact.placement)) continue;
                // A peer can acquire its logical owner later without changing physical membership.
                if (cache->complete && !placed_peer_append(cache, peer)) cache->complete = 0;
                if ((include_self || peer != writer) && peer->plane.owner.id)
                    placed_peer_invalidate(peer, writer, reason, at, part);
            }
            placed_peer_report(0, 0, !cache->complete, include_self, cache->complete ? cache->count : 0);
            return;
        }
        placed_peer_report(0, 0, 1, include_self, 0);
    }
    for (VkNativeImageHold *peer = pool->bound_images; peer; peer = peer->pool_next)
        if ((include_self || peer != writer) && peer->plane.owner.id && placed_overlap(actual, &peer->fact.placement))
            placed_peer_invalidate(peer, writer, reason, at, part);
}

static void placed_unknown_write_locked(const VkNativeImageHold *writer, const char *reason,
                                        RcRegistryPosition at, uint64_t part) {
    placed_overlap_written(writer, 1, reason, at, part);
}

void vk_native_placed_unknown_draw_write(VkImage image, const char *reason, uint64_t part) {
    if (!image) return;
    native_image_lock();
    const VkNativeImageHold *hold = *native_image_link(image);
    if (hold && hold->pool_placement) placed_unknown_write_locked(hold, reason, (RcRegistryPosition){0}, part);
    plat_rmutex_unlock(&cmd_lock);
}

void vk_native_placed_unknown_write_reason(VkImage image, const char *reason) {
    vk_native_placed_unknown_draw_write(image, reason, 0);
}

static int placed_plane_predecessor_locked(VkNativeImageHold *hold, RcRegistryPosition read,
          RcRegistryNativeRecording recording, RcRegistryNativeAttachment *version) {
    const VkImagePlane *plane = &hold->plane;
    const uint64_t identity = (uint64_t)(uintptr_t)hold->image;
    const RcRegistryImageBinding binding = {identity, plane->owner};
    RcRegistry *registry = rc_registry_runtime();
    const int retained = rc_registry_native_attachment_read(registry, binding, plane->birth, read, recording, version);
    const int current = retained && rc_registry_placed_image_read_frontier(registry, binding, plane->interval,
        version->output, hold->placed_layout.at.initialized, read, 0, vk_sync_graphics_queue_epoch(), hold->placed_frontier);
    if (!current && rt_knob("PLACED_IMAGE_TRACE", "0")) {
        static unsigned reports;
        if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 32)
            rt_log("resource-core placed-image qualification reason=%s scene=%llu ordinal=%llu birth=%llu image=%p "
                   "prior_scene=%llu prior_ordinal=%llu", retained ? "opaque-or-overlapping-authority" : "no-ordered-version",
                   (unsigned long long)read.scene, (unsigned long long)read.ordinal,
                   (unsigned long long)plane->birth, (void *)hold->image, (unsigned long long)plane->output.scene,
                   (unsigned long long)plane->output.ordinal);
    }
    return current;
}

static int placed_plane_effect_locked(VkNativeImageHold *hold, RcRegistryPosition output) {
    const uint64_t image = (uint64_t)(uintptr_t)hold->image;
    const VkImagePlane *plane = &hold->plane;
    const RcRegistryImageWriteExtent actual = {plane->interval, plane->owner};
    resource_effects_image_record_extents(image, &actual, 1);
    // The declaration recognizes the actual native writer. Neither the guest bytes nor a different Vulkan image
    // can use these opaque optimal-tiled contents as a canonical byte projection.
    if (resource_effects_image_emitted_intervals(image, &plane->interval, &plane->owner, 1, output, 0)) return 1;
    resource_effects_image_written_interval(image, plane->interval);
    return 0;
}

static int placed_plane_write_locked(VkNativeImageHold *hold, RcRegistryPosition output,
                                     RcRegistryNativeRecording recording, int whole, int authored) {
    VkImagePlane *plane = &hold->plane;
    if (!plane->owner.id || !hold->uses || plane->birth != hold->fact.generation || !recording.part ||
        !recording.command || !rc_registry_position_valid(output) || !(output.ordinal & 1)) return 0;
    const uint64_t identity = (uint64_t)(uintptr_t)hold->image;
    const RcRegistryImageBinding binding = {identity, plane->owner};
    if (!rc_registry_position_compare(plane->output, output) && plane->batch == recording.part) {
        if (!authored || placed_plane_effect_locked(hold, output)) return 1;
        placed_unknown_write_locked(hold, "authored-write-rejected", output, recording.part);
        return 0;
    }
    RcRegistryNativeAttachment prior;
    RcRegistry *registry = rc_registry_runtime();
    const RcRegistryPosition read = {output.scene, output.ordinal - 1};
    const char *failure = NULL;
    if (!whole && !placed_plane_predecessor_locked(hold, read, recording, &prior))
        failure = "plane-write-missing-predecessor";
    else if (!rc_registry_placed_image_written(registry, binding, plane->interval, output, whole))
        failure = "plane-write-placement-rejected";
    else if (!rc_registry_native_attachment_write(registry, binding, plane->birth, output, recording, whole))
        failure = "plane-write-recording-rejected";
    else if (authored && !placed_plane_effect_locked(hold, output))
        failure = "plane-write-effect-rejected";
    if (failure) {
        placed_lifecycle_lost(hold, hold, failure, output, recording.part);
        rc_registry_native_attachment_discard(registry, binding);
        plane->output = (RcRegistryPosition){0};
        hold->placed_frontier = (RcRegistryOpaqueFrontier){0};
        return 0;
    }
    placed_overlap_written(hold, 0, NULL, output, recording.part);
    // The registry tracks opaque backing hazards. None of this publishes a raw or alternate byte projection.
    plane->output = output;
    plane->batch = recording.part;
    plane->completed = 0;
    if (whole) {
        plane->initialization = (RcRegistryNativeImageOrder){output, recording};
        hold->placed_layout = (VkPlacedLayout){.at = plane->initialization};
        hold->placed_frontier = rc_registry_opaque_frontier_before(registry, vk_sync_graphics_queue_epoch(), output);
    }
    if (rt_knob("PLACED_IMAGE_TRACE", "0")) {
        static unsigned budget[2];
        const unsigned world = frame_step_world_us() >= 0;
        if (__atomic_fetch_add(&budget[world], 1, __ATOMIC_RELAXED) < 32) {
            const VkNativePlacement *physical = &hold->fact.placement;
            rt_log("resource-core placed-image written world=%u scene=%llu ordinal=%llu part=%llu command=%#llx "
                   "whole=%d seed_scene=%llu seed_ordinal=%llu birth=%llu owner=%llu image=%p format=%u aspect=%u "
                   "mapping=%llu backing=%llu native_pool=%llu memory=%p offset=%llu bytes=%llu",
                   world, (unsigned long long)output.scene, (unsigned long long)output.ordinal,
                   (unsigned long long)recording.part, (unsigned long long)recording.command, whole,
                   (unsigned long long)plane->initialization.initialized.scene,
                   (unsigned long long)plane->initialization.initialized.ordinal,
                   (unsigned long long)plane->birth, (unsigned long long)plane->owner.id, (void *)hold->image,
                   (unsigned)plane->recipe.format, (unsigned)plane->recipe.aspect,
                   (unsigned long long)plane->interval.mapping, (unsigned long long)plane->interval.range.backing,
                   (unsigned long long)hold->pool_placement->native_publication, (void *)physical->memory,
                   (unsigned long long)physical->offset, (unsigned long long)physical->size);
        }
    }
    return 1;
}

int vk_native_placed_seed(const VkImagePlaneWrite *write) {
    VkNativeImageHold *hold = write->native;
    if (!hold) return 0;
    native_image_lock();
    const int exact = hold->pool_placement && hold->plane.owner.id == write->plane.owner.id &&
        hold->plane.birth == write->plane.birth && placed_plane_write_locked(hold, write->output,
            (RcRegistryNativeRecording){write->batch, vk_exec_recording_command()}, 1, 0);
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

static int native_plane_record_write(const VkImagePlaneWrite *write, int project) {
    VkNativeImageHold *hold = write->native;
    native_image_lock();
    hold->storage_zero_seed = 0;
    if (hold->pool_placement) {
        const int valid = hold->plane.owner.id == write->plane.owner.id &&
            hold->plane.birth == write->plane.birth && placed_plane_write_locked(hold, write->output,
                (RcRegistryNativeRecording){write->batch, vk_exec_recording_command()}, !write->preserves, 1);
        plat_rmutex_unlock(&cmd_lock);
        return valid;
    }
    const VkImagePlane *p = &hold->plane;
    const uint64_t native = (uint64_t)(uintptr_t)hold->image;
    int current = hold->uses && p->owner.id == write->plane.owner.id &&
        p->birth == write->plane.birth && p->topology == vk_native_effect_topology();
    int physical = 0;
    if (current) {
        // The issued command advances the independent native version only with a whole write or a proved prior
        // physical version. The following projection must prove any guest-byte authority separately.
        physical = rc_registry_native_attachment_write(rc_registry_runtime(), (RcRegistryImageBinding){native, p->owner}, p->birth,
            write->output, (RcRegistryNativeRecording){write->batch, vk_exec_recording_command()}, !write->preserves);
    }
    if (current && project) {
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
    if (current && project) {
        hold->plane.output = write->output;
        hold->plane.batch = write->batch;
        hold->plane.completed = 0;
        if (!write->preserves)
            hold->plane.initialization = (RcRegistryNativeImageOrder){write->output,
                {write->batch, vk_exec_recording_command()}};
        native_plane_dependency_changed();
    } else if (p->owner.id) {
        native_plane_watch_lost(p, "unchecked-write-before-load");
        if (rc_registry_position_valid(hold->plane.output)) native_plane_dependency_changed();
        hold->plane.output = (RcRegistryPosition){0};
        rc_registry_image_hold_unordered(rc_registry_runtime(), native, &p->owner, 1);
    }
    plat_rmutex_unlock(&cmd_lock);
    return project ? current : physical;
}

int vk_native_plane_write(const VkImagePlaneWrite *write) {
    return native_plane_record_write(write, 1);
}

int vk_native_plane_copy_issued(const VkImagePlaneWrite *write) {
    RcRegistryPosition issued = vk_exec_resource_position();
    issued.ordinal |= 1;
    return write->native && !rc_registry_position_compare(issued, write->output) &&
        native_plane_record_write(write, 0);
}

void vk_native_transfer_fact(VkImage image, RcRegistryPosition read, RcRegistryNativeRecording recording,
                              VkTransferPlaneFact *out) {
    native_image_lock();
    const VkNativeImageHold *hold = *native_image_link(image);
    if (hold) {
        const VkNativeImageFact *f = &hold->fact;
        const VkImagePlane *plane = &hold->plane;
        *out = (VkTransferPlaneFact){.memory = f->placement.memory, .offset = f->placement.offset,
            .size = f->placement.size, .birth = f->generation, .owner = plane->owner.id,
            .initialization = f->init, .initial_position = f->init_position};
        if (rc_registry_position_compare(plane->output, read) < 0) {
            out->plane_output = plane->output;
            out->plane_part = plane->batch;
            out->plane_completed = plane->completed;
        }
        RcRegistryNativeAttachment version;
        const RcRegistryImageBinding binding = {(uint64_t)(uintptr_t)image, plane->owner};
        if (plane->owner.id && rc_registry_native_attachment_read(rc_registry_runtime(), binding,
                plane->birth, read, recording, &version)) {
            out->physical_seed = version.initialized;
            out->physical_output = version.output;
            out->physical_version = version.version;
            out->physical_part = version.recording.part;
            out->physical_completed = version.completed;
        }
        if (rc_registry_position_compare(f->last_effect, read) < 0) out->last_effect = f->last_effect;
    }
    plat_rmutex_unlock(&cmd_lock);
}

static RcRegistryImageBinding plane_binding(const VkNativeImageHold *hold) {
    return (RcRegistryImageBinding){(uint64_t)(uintptr_t)hold->image, hold->plane.owner};
}

int vk_native_plane_attachment_read(VkNativeImageHold *hold, const VkTexImage *chosen, RcRegistryPosition at,
    RcRegistryNativeRecording recording, VkImagePlane *plane, RcRegistryNativeAttachment *version) {
    if (!hold || !chosen || chosen->mirrored || chosen->gone) return 0;
    native_image_lock();
    const VkImagePlane *p = &hold->plane;
    int found = hold->uses && hold->image == chosen->image && p->owner.id &&
        p->birth == hold->fact.generation &&
        (hold->pool_placement ? p->recipe.bound && chosen->bound : !chosen->bound && p->topology == vk_native_effect_topology()) &&
        p->recipe.format == chosen->format && p->recipe.aspect == chosen->aspect &&
        p->recipe.width == chosen->width && p->recipe.height == chosen->height &&
        (hold->pool_placement ? placed_plane_predecessor_locked(hold, at, recording, version) :
            rc_registry_native_attachment_read(rc_registry_runtime(), plane_binding(hold), p->birth, at, recording, version));
    if (found) *plane = *p;
    plat_rmutex_unlock(&cmd_lock);
    return found;
}

#include "vk_compute_storage_memory.inc"

static int placed_transfer_shape(const VkNativeImageHold *hold, const VkTexImage *chosen) {
    return hold && chosen && hold->uses && hold->pool_placement && hold->plane.owner.id &&
        chosen->bound && !chosen->gone && !chosen->mirrored && hold->image == chosen->image &&
        hold->plane.birth == hold->fact.generation && hold->plane.recipe.format == chosen->format &&
        hold->plane.recipe.aspect == chosen->aspect && hold->plane.recipe.levels == chosen->levels &&
        hold->plane.recipe.layers == chosen->layers && hold->plane.recipe.width == chosen->width &&
        hold->plane.recipe.height == chosen->height;
}

int vk_native_placed_transfer_version(VkNativeImageHold *hold, const VkTexImage *chosen, RcRegistryPosition read,
        RcRegistryNativeAttachment *version, const VkTexImage **opaque, VkImagePlane *plane) {
    native_image_lock();
    const int shape = placed_transfer_shape(hold, chosen);
    const int exact = shape && rc_registry_placed_image_version(rc_registry_runtime(),
        plane_binding(hold), hold->plane.birth, read, version);
    placed_lifecycle_copy(hold, read, shape, exact ? version : NULL);
    // The caller already selected this image and retained its exact original allocation in this part.
    // Without a content version only that physical custody is available to the original copy.
    if (!exact && shape && opaque && rc_registry_position_open(rc_registry_runtime(), read)) {
        *plane = hold->plane;
        *opaque = &hold->immutable_plane_recipe;
    }
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

const VkTexImage *vk_native_placed_transfer_read(VkNativeImageHold *hold, const VkTexImage *chosen, RcRegistryPosition read,
        uint64_t expected, int already_queued, VkImagePlane *plane, int *opaque) {
    native_image_lock();
    const VkTexImage *selected = NULL;
    RcRegistryNativeAttachment version;
    RcRegistryPlacedCopyDecision decision = {.gate = RC_PLACED_COPY_VERSION};
    static unsigned reports[2];
    const int setting = rt_knob("PLACED_PHYSICAL_TRACE", "0");
    const int world = setting && frame_step_world_us() >= 0;
    const int trace = setting && __atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) < 16;
    if (placed_transfer_shape(hold, chosen) && rc_registry_placed_image_version(rc_registry_runtime(),
        plane_binding(hold), hold->plane.birth, read, &version) && version.version == expected) {
        const int checked = rc_registry_placed_image_read_checked(rc_registry_runtime(), plane_binding(hold),
            hold->plane.interval, version.output, hold->placed_layout.at.initialized, read, already_queued,
            vk_sync_graphics_queue_epoch(), hold->placed_frontier, trace || opaque ? &decision : NULL);
        // An unresolved writer forbids a typed content claim. The original command may still retain the
        // exact already-selected physical image for its fallback, with a separate disjoint destination check.
        const int fallback = !checked && opaque && decision.gate == RC_PLACED_COPY_BLOCKED &&
            decision.blocker_kind == RC_REGISTRY_UNKNOWN && !decision.blocker_scope;
        if (checked || fallback) {
            if (opaque) *opaque = fallback;
            *plane = hold->plane;
            selected = &hold->immutable_plane_recipe;
        }
    }
    plat_rmutex_unlock(&cmd_lock);
    if (trace)
        rt_log("resource-core placed-physical decision scene=%llu ordinal=%llu image=%p "
               "version=%llu queued=%d gate=%u disjoint=%llu memory=%#llx offset=%llu bytes=%llu "
               "blocker=%llu blocker_scene=%llu blocker_ordinal=%llu blocker_part=%llu blocker_cb=%#llx "
               "blocker_kind=%u blocker_state=%u blocker_scope=%u completed_epoch=%llu completed_point=%llu completed_part=%llu",
               (unsigned long long)read.scene, (unsigned long long)read.ordinal, (void *)chosen->image,
               (unsigned long long)expected, already_queued, decision.gate,
               (unsigned long long)decision.disjoint, (unsigned long long)decision.memory.identity,
               (unsigned long long)decision.memory.offset, (unsigned long long)decision.memory.bytes,
               (unsigned long long)decision.blocker, (unsigned long long)decision.blocker_at.scene,
               (unsigned long long)decision.blocker_at.ordinal, (unsigned long long)decision.blocker_recording.part,
               (unsigned long long)decision.blocker_recording.command, decision.blocker_kind, decision.blocker_state,
               decision.blocker_scope, (unsigned long long)decision.blocker_completion.epoch,
               (unsigned long long)decision.blocker_completion.point,
               (unsigned long long)decision.blocker_completion.part);
    return selected;
}

int vk_native_placed_layout_current(VkNativeImageHold *hold, const VkTexImage *chosen, VkPlacedLayout *out) {
    native_image_lock();
    const int exact = placed_transfer_shape(hold, chosen) &&
        rc_registry_position_valid(hold->placed_layout.at.initialized);
    if (exact) *out = hold->placed_layout;
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

int vk_native_placed_layout_issued(const VkImagePlaneWrite *write) {
    VkNativeImageHold *hold = write->native;
    if (!hold) return 0;
    native_image_lock();
    const RcRegistryNativeRecording recording = {write->batch, vk_exec_recording_command()};
    const int exact = hold->pool_placement && hold->plane.owner.id == write->plane.owner.id &&
        hold->plane.birth == write->plane.birth && recording.part && recording.command &&
        rc_registry_position_valid(write->output);
    if (exact) {
        // Publishing layout alone leaves the actual texel definedness unresolved.
        placed_overlap_written(hold, 1, "layout-discard", write->output, write->batch);
        hold->placed_layout = (VkPlacedLayout){.at = {write->output, recording}};
    }
    plat_rmutex_unlock(&cmd_lock);
    return exact;
}

const char *vk_native_placed_attachment_issued(const VkImagePlaneWrite *write, VkPlacedLayout established) {
    VkNativeImageHold *hold = write->native;
    if (!hold) return "missing-publication-hold";
    native_image_lock();
    VkImagePlane *plane = &hold->plane;
    const VkPlacedLayout actual = hold->placed_layout;
    const RcRegistryNativeRecording recording = {write->batch, vk_exec_recording_command()};
    const int layout_order = rc_registry_position_compare(actual.at.initialized, write->output);
    const int same_recording = recording.part == actual.at.recording.part && recording.command == actual.at.recording.command;
    const int exact = hold->pool_placement && plane->owner.id == write->plane.owner.id &&
        plane->birth == write->plane.birth && recording.part && recording.command &&
        !rc_registry_position_compare(actual.at.initialized, established.at.initialized) &&
        actual.at.recording.part == established.at.recording.part &&
        actual.at.recording.command == established.at.recording.command &&
        (layout_order < 0 || (!layout_order && same_recording));
    const char *failure = "changed-publication-receipt";
    if (exact) {
        RcRegistry *registry = rc_registry_runtime();
        const RcRegistryImageBinding binding = plane_binding(hold);
        const int same_output = !rc_registry_position_compare(plane->output, write->output) && plane->batch == write->batch;
        if (!rc_registry_placed_image_written(registry, binding, plane->interval, write->output, 0))
            failure = "placement-writer-horizon";
        else if (!same_output && !rc_registry_placed_attachment_advance(registry, binding, plane->birth, write->output,
                                                                         recording, plane->initialization.initialized))
            failure = "attachment-advance";
        else if (!placed_plane_effect_locked(hold, write->output))
            failure = "emitted-attachment-extent";
        else {
            placed_overlap_written(hold, 0, NULL, write->output, write->batch);
            plane->output = write->output;
            plane->batch = write->batch;
            plane->completed = 0;
            failure = NULL;
            if (rt_knob("PLACED_IMAGE_TRACE", "0")) {
                static unsigned reports[2];
                const unsigned world = frame_step_world_us() >= 0;
                if (__atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) < 48)
                    rt_log("resource-core placed-image attachment-output world=%u birth=%llu owner=%llu image=%p "
                           "scene=%llu ordinal=%llu part=%llu established_scene=%llu established_ordinal=%llu definedness=%s",
                           world, (unsigned long long)plane->birth, (unsigned long long)plane->owner.id, (void *)hold->image,
                           (unsigned long long)write->output.scene, (unsigned long long)write->output.ordinal,
                           (unsigned long long)write->batch, (unsigned long long)actual.at.initialized.scene,
                           (unsigned long long)actual.at.initialized.ordinal,
                           rc_registry_position_valid(plane->initialization.initialized) ? "candidate-initialized" : "opaque");
            }
        }
        if (failure) {
            placed_lifecycle_lost(hold, hold, failure, write->output, write->batch);
            rc_registry_native_attachment_discard(registry, binding);
            plane->output = (RcRegistryPosition){0};
            hold->placed_frontier = (RcRegistryOpaqueFrontier){0};
        }
    }
    plat_rmutex_unlock(&cmd_lock);
    return failure;
}

int vk_native_plane_opaque_copy_issued(const VkImagePlaneWrite *write) {
    VkNativeImageHold *hold = write->native;
    if (!hold) return 0;
    native_image_lock();
    hold->storage_zero_seed = 0;
    const RcRegistryNativeRecording recording = {write->batch, vk_exec_recording_command()};
    const int exact = hold->plane.owner.id == write->plane.owner.id && hold->plane.birth == write->plane.birth;
    int recorded = 0;
    if (exact) {
        RcRegistry *registry = rc_registry_runtime();
        const RcRegistryImageBinding binding = plane_binding(hold);
        // A full layout seed can occur earlier during this same original copy. The absorbed seed is real,
        // but any region copied from an opaque current source revokes a whole-texel guarantee.
        RcRegistryNativeAttachment latest;
        if (rc_registry_native_attachment_read(registry, binding, hold->plane.birth,
                (RcRegistryPosition){write->output.scene, write->output.ordinal+1}, recording, &latest) &&
            !rc_registry_position_compare(latest.output, write->output)) rc_registry_native_attachment_discard(registry, binding);
        recorded = (!hold->pool_placement ||
            rc_registry_placed_image_written(registry, binding, hold->plane.interval, write->output, 0)) &&
            rc_registry_placed_attachment_advance(registry, binding, hold->plane.birth, write->output, recording,
                                                   (RcRegistryPosition){0});
        if (hold->pool_placement && recorded) {
            recorded = placed_plane_effect_locked(hold, write->output);
            if (recorded) {
                placed_overlap_written(hold, 0, NULL, write->output, write->batch);
                hold->plane.output = write->output;
                hold->plane.batch = write->batch;
                hold->plane.completed = 0;
            }
        } else if (!hold->pool_placement) {
            if (rc_registry_position_valid(hold->plane.output)) native_plane_dependency_changed();
            hold->plane.output = (RcRegistryPosition){0};
            rc_registry_image_hold_unordered(registry, binding.image, &binding.hold, 1);
        }
        if (!recorded) rc_registry_native_attachment_discard(registry, binding);
        hold->plane.initialization = (RcRegistryNativeImageOrder){0};
    }
    plat_rmutex_unlock(&cmd_lock);
    return recorded;
}

void vk_native_plane_attachment_update(VkImage image, RcRegistryPosition output, RcRegistryNativeRecording recording) {
    if (!image) return;
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    if (hold) hold->storage_zero_seed = 0;
    if (hold && hold->plane.owner.id) {
        if (hold->pool_placement) {
            if (!recording.part || !vk_native_effect_plane_check(hold->plane.interval, output) ||
                !placed_plane_write_locked(hold, output, recording, 0, 1)) {
                if (recording.part) placed_unknown_write_locked(hold, "attachment-update-rejected", output, recording.part);
                else {
                    placed_lifecycle_lost(hold, hold, "attachment-without-recording", output, 0);
                    rc_registry_native_attachment_discard(rc_registry_runtime(), plane_binding(hold));
                }
            }
        } else if (hold->plane.topology != vk_native_effect_topology() || !recording.part)
            rc_registry_native_attachment_discard(rc_registry_runtime(), plane_binding(hold));
        else
            rc_registry_native_attachment_write(rc_registry_runtime(), plane_binding(hold), hold->plane.birth, output, recording, 0);
    }
    plat_rmutex_unlock(&cmd_lock);
}

void vk_native_plane_attachment_discard(VkImage image) {
    vk_native_plane_attachment_update(image, (RcRegistryPosition){0}, (RcRegistryNativeRecording){0});
}

void vk_native_plane_attachment_load_issued(const VkImagePlane *selected, const RcRegistryNativeAttachment *version,
    VkImageView view, VkImageLayout layout, RcRegistryPosition at, uint64_t batch) {
    if (!view || !version->version || !batch || !rt_knob("NATIVE_CUSTODY_LOG", "0")) return;
    static uint64_t last[2];
    static uint32_t trace_count;
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    unsigned index = selected->recipe.aspect == VK_IMAGE_ASPECT_DEPTH_BIT;
    const uint64_t window = frame / 120 + 1;
    if (rt_knob("NATIVE_ATTACHMENT_TRACE", "0")) {
        if (__atomic_fetch_add(&trace_count, 1, __ATOMIC_RELAXED) >= 64) return;
    } else if (__atomic_exchange_n(&last[index], window, __ATOMIC_RELAXED) == window) return;
    rt_log("resource-core native-attachment load-issued scene=%llu ordinal=%llu part=%llu seed_scene=%llu seed_ordinal=%llu "
           "prior_scene=%llu prior_ordinal=%llu prior_part=%llu prior_completed=%d owner=%llu birth=%llu version=%llu "
           "image=%p view=%p format=%d aspect=%u layout=%u mapping=%llu backing=%llu frame=%llu domain=%s",
           (unsigned long long)at.scene, (unsigned long long)at.ordinal, (unsigned long long)batch,
           (unsigned long long)version->initialized.scene, (unsigned long long)version->initialized.ordinal,
           (unsigned long long)version->output.scene, (unsigned long long)version->output.ordinal,
           (unsigned long long)version->recording.part, version->completed, (unsigned long long)selected->owner.id,
           (unsigned long long)version->birth, (unsigned long long)version->version, (void *)selected->recipe.image,
           (void *)view, selected->recipe.format, (unsigned)selected->recipe.aspect, (unsigned)layout,
           (unsigned long long)selected->interval.mapping, (unsigned long long)selected->interval.range.backing,
           (unsigned long long)frame, selected->recipe.bound ? "pool-native" : "native-only");
}

void vk_native_plane_finish(VkNativeImageHold *hold, uint64_t batch, int handed) {
    native_image_lock();
    native_compute_storage_finish_locked(hold, batch, handed);
    if (!handed && (hold->plane.batch == batch || hold->placed_layout.at.recording.part == batch))
        placed_lifecycle_lost(hold, NULL, "known-unhanded", hold->plane.output, batch);
    if (hold->plane.owner.id)
        rc_registry_native_attachment_finish(rc_registry_runtime(), plane_binding(hold), batch, handed);
    if (hold->placed_layout.at.recording.part == batch) {
        if (handed) hold->placed_layout.completed = 1;
        else {
            hold->placed_layout = (VkPlacedLayout){0};
            hold->plane.initialization = (RcRegistryNativeImageOrder){0};
        }
    }
    if (hold->plane.batch == batch) {
        if (handed) hold->plane.completed = 1;
        else {
            native_plane_watch_lost(&hold->plane, "unhanded-before-load");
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
        placed_lifecycle_lost(hold, hold, "compatibility-revoke", (RcRegistryPosition){0}, 0);
        native_plane_watch_lost(&hold->plane, "compatibility-write-before-load");
        hold->placed_frontier = (RcRegistryOpaqueFrontier){0};
        if (rc_registry_position_valid(hold->plane.output)) native_plane_dependency_changed();
        hold->plane.output = (RcRegistryPosition){0};
        rc_registry_image_hold_unordered(rc_registry_runtime(), (uint64_t)(uintptr_t)image, &hold->plane.owner, 1);
    }
    plat_rmutex_unlock(&cmd_lock);
}
