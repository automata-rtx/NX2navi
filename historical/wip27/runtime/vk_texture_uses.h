// Included by vk_texture.c after its material/content helpers. The texture lock owns these tables and all core
// transitions. Queue hand-over only publishes a leaf atomic state; it never acquires the texture or upload lock.
#pragma once
#include "resource_command_effects.h"

#include "vk_regular_buffer.h"
#include "direct_sample_native.h"

enum { TEXTURE_USE_BUCKETS = 256, TEXTURE_IMAGE_BUCKETS = 4096,
       TEXTURE_USE_LIMIT = 262144, TEXTURE_BATCH_LIMIT = 8192, TEXTURE_PUBLICATION_LIMIT = 4096 };
enum { TEXTURE_BATCH_RECORDING, TEXTURE_BATCH_SEALED, TEXTURE_BATCH_HANDED, TEXTURE_BATCH_ABANDONED };

typedef struct TextureUseNode {
    TextureMaterialUse use;
    struct TextureUseNode *next, *prev, *hash_next;
    struct TextureUseNode *instance_prev, *instance_next;
    struct TextureUseNode *publication_pending_next;
    uint32_t publication_refs;
    uint8_t publication_pending;
} TextureUseNode;

typedef struct TextureNativeUse {
    VkNativeImageHold *hold;
    struct TextureNativeUse *next;
} TextureNativeUse;

typedef struct TextureSamplerUse {
    VkSamplerSetLease *lease;
    const TextureImagePublication *sealed_images;
    struct TextureSamplerUse *next;
} TextureSamplerUse;

typedef struct TextureOutputUse {
    VkNativeOutputVersion version;
    struct TextureOutputUse *next;
    int reported, issued;
} TextureOutputUse;

typedef struct RegularBufferBatchUse {
    struct RegularBufferBatchUse *next;
    void *storage;
    VkRegularBufferStorage kind;
    VkBuffer buffer;
} RegularBufferBatchUse;

struct TextureEffectPart {
    uint32_t refs, handover, completed;
    RcRegistryGraphicsStamp graphics;
};

struct TextureUseBatch {
    uint64_t id, fence, upload_submitted, queue_point;
    uint32_t handover, material_nodes;
    TextureEffectPart *effect_part;
    TextureUseNode *head, *buckets[TEXTURE_USE_BUCKETS];
    TextureNativeUse *native;
    TextureSamplerUse *samplers;
    RegularBufferBatchUse *buffers;
    TextureOutputUse *outputs;
    struct TextureUseBatch *next, *active_next;
};
typedef struct TexturePublicationNative {
    VkNativeImageHold *hold;
    struct TexturePublicationNative *next;
} TexturePublicationNative;

struct TextureImagePublication {
    TextureUseNode *head, *buckets[TEXTURE_USE_BUCKETS];
    uint64_t last_batch, required_upload;
    uint64_t negative_native_retirement, negative_material_retirement;
    int upload_max_dirty;
    struct TexturePublicationEntry *entries;
    TextureUseNode *pending;
    TexturePublicationNative *pending_native;
    TexturePublicationNative *direct_native;
    nvn_hmap direct_native_by_image;
    uint32_t entry_limit, entry_count, entry_capacity;
};
typedef struct TexturePublicationEntry {
    uint32_t index;
    TextureUseNode *use;
    VkImage image;
    VkNativeImageHold *native;
} TexturePublicationEntry;

static int texture_publication_entry_live(const TexturePublicationEntry *entry) {
    return entry->use || entry->native;
}
static struct {
    TextureMaterialInstance *images[TEXTURE_IMAGE_BUCKETS];
    TextureUseBatch *active[TEXTURE_USE_BUCKETS], *sealed_head, *sealed_tail;
    uint64_t next_batch, completed, upload_completed;
    uint32_t nodes, batches, publications, native_nodes, output_nodes;
    uint32_t open_material_nodes, sealed_material_nodes, present_material_nodes;
    uint32_t peak_open_material, peak_sealed_material, peak_publication_material;
    uint32_t peak_single_part, peak_batches, peak_native, peak_output;
    uint32_t prefix_reports;
    uint64_t prefixes, retired_parts, retired_material_nodes;
} texture_uses;

static unsigned texture_use_hash(uint64_t value, unsigned mask) {
    value ^= value >> 33; value *= UINT64_C(0xff51afd7ed558ccd); value ^= value >> 33;
    return (unsigned)value & mask;
}
static unsigned texture_use_image_hash(VkImage image) {
    return texture_use_hash((uint64_t)(uintptr_t)image, TEXTURE_IMAGE_BUCKETS - 1);
}
static TextureMaterialInstance *content_use_image_find(VkImage image) {
    for (TextureMaterialInstance *p = texture_uses.images[texture_use_image_hash(image)]; p; p = p->use_map_next)
        if (p->value.image == image) return p;
    return NULL;
}
static void content_use_image_add(TextureMaterialInstance *instance) {
    if (!instance || instance->use_mapped) return;
    if (content_use_image_find(instance->value.image)) rt_fatal("vk: material image identity already published");
    unsigned at = texture_use_image_hash(instance->value.image);
    instance->use_map_next = texture_uses.images[at];
    texture_uses.images[at] = instance;
    instance->use_mapped = 1;
}
static void content_use_image_remove(TextureMaterialInstance *instance) {
    if (!instance || !instance->use_mapped) return;
    TextureMaterialInstance **link = &texture_uses.images[texture_use_image_hash(instance->value.image)];
    while (*link && *link != instance) link = &(*link)->use_map_next;
    if (!*link || instance->lifetime.captures || instance->use_head)
        rt_fatal("vk: material image retired while published or recorded");
    *link = instance->use_map_next;
    instance->use_map_next = NULL; instance->use_mapped = 0;
}
static TextureUseNode *texture_use_find(TextureUseNode *const *buckets, const TextureMaterialInstance *instance) {
    unsigned at = texture_use_hash(instance->value.id, TEXTURE_USE_BUCKETS - 1);
    for (TextureUseNode *p = buckets[at]; p; p = p->hash_next)
        if (p->use.instance == instance) return p;
    return NULL;
}
static TextureUseNode *texture_use_insert(TextureUseNode **head, TextureUseNode **buckets, TextureMaterialInstance *instance,
                                         const TextureMaterialUse *previous) {
    TextureUseNode *existing = texture_use_find(buckets, instance);
    if (existing) return existing;
    if (texture_uses.nodes == TEXTURE_USE_LIMIT)
        rt_fatal("vk: recorded material-use capacity exhausted (open=%u sealed=%u publications=%u batches=%u)",
                 texture_uses.open_material_nodes, texture_uses.sealed_material_nodes,
                 texture_uses.nodes - texture_uses.open_material_nodes - texture_uses.sealed_material_nodes - texture_uses.present_material_nodes,
                 texture_uses.batches);
    TextureUseNode *node = calloc(1, sizeof *node);
    if (!node) rt_fatal("vk: allocating recorded material use");
    // A wanted image copied between descriptor sets may already be detached from its material. Its lookup entry
    // remains valid while an existing recording/publication owns it, and that owning ticket is the exact provider.
    if (!previous && instance->use_head) previous = &instance->use_head->use;
    RcLifetimeResult result = previous ? texture_material_use_fork(previous, &node->use) :
                                        texture_material_use_begin(instance->material, &node->use);
    if (result != RC_LIFETIME_OK || node->use.instance != instance)
        rt_fatal("vk: stale material image publication (%d)", (int)result);
    unsigned at = texture_use_hash(instance->value.id, TEXTURE_USE_BUCKETS - 1);
    node->next = *head;
    if (node->next) node->next->prev = node;
    *head = node;
    node->hash_next = buckets[at]; buckets[at] = node;
    node->instance_next = instance->use_head;
    if (node->instance_next) node->instance_next->instance_prev = node;
    instance->use_head = node;
    texture_uses.nodes++;
    return node;
}
static void texture_batch_insert(TextureUseBatch *batch, TextureMaterialInstance *instance, const TextureMaterialUse *previous) {
    const uint32_t before = texture_uses.nodes;
    texture_use_insert(&batch->head, batch->buckets, instance, previous);
    const uint32_t added = texture_uses.nodes - before;
    batch->material_nodes += added;
    texture_uses.open_material_nodes += added;
    if (batch->material_nodes > texture_uses.peak_single_part)
        texture_uses.peak_single_part = batch->material_nodes;
    if (texture_uses.open_material_nodes > texture_uses.peak_open_material)
        texture_uses.peak_open_material = texture_uses.open_material_nodes;
}

static void texture_use_unlink(TextureUseNode *node) {
    TextureMaterialInstance *instance = node->use.instance;
    if (node->instance_prev) node->instance_prev->instance_next = node->instance_next;
    else instance->use_head = node->instance_next;
    if (node->instance_next) node->instance_next->instance_prev = node->instance_prev;
}
static TextureUseBatch *texture_use_active(uint64_t fence, int create) {
    if (!fence) return NULL; // A guest query outside an actual replay recording is not a scene consumer.
    unsigned at = texture_use_hash(fence, TEXTURE_USE_BUCKETS - 1);
    for (TextureUseBatch *p = texture_uses.active[at]; p; p = p->active_next)
        if (p->fence == fence) return p;
    if (!create) return NULL;
    if (texture_uses.batches == TEXTURE_BATCH_LIMIT || texture_uses.next_batch == UINT64_MAX)
        rt_fatal("vk: recorded material-batch capacity exhausted");
    TextureUseBatch *batch = calloc(1, sizeof *batch);
    if (!batch) rt_fatal("vk: allocating recorded material batch");
    batch->id = ++texture_uses.next_batch; batch->fence = fence;
    batch->active_next = texture_uses.active[at]; texture_uses.active[at] = batch;
    texture_uses.batches++;
    if (texture_uses.batches > texture_uses.peak_batches) texture_uses.peak_batches = texture_uses.batches;
    return batch;
}
#include "vk_gpu_output_observer_batch.inc"

static void texture_use_active_remove(TextureUseBatch *batch) {
    TextureUseBatch **link = &texture_uses.active[texture_use_hash(batch->fence, TEXTURE_USE_BUCKETS - 1)];
    while (*link && *link != batch) link = &(*link)->active_next;
    if (!*link) rt_fatal("vk: missing recording material batch");
    *link = batch->active_next; batch->active_next = NULL;
    texture_uses.open_material_nodes -= batch->material_nodes;
}

static void effect_part_unref(TextureEffectPart *part) {
    if (part && !__atomic_sub_fetch(&part->refs, 1, __ATOMIC_ACQ_REL)) free(part);
}

static TextureEffectPart *effect_part_ref_locked(TextureUseBatch *batch) {
    if (!batch->effect_part) {
        batch->effect_part = malloc(sizeof *batch->effect_part);
        if (batch->effect_part) *batch->effect_part = (TextureEffectPart){.refs = 1};
    }
    TextureEffectPart *part = batch->effect_part;
    if (part && !__atomic_add_fetch(&part->refs, 1, __ATOMIC_RELAXED))
        rt_fatal("vk: recording part reference overflow");
    return part;
}

TextureEffectPart *vk_texture_effect_part_reference(uint64_t fence) {
    if (!fence) return NULL;
    lock();
    TextureEffectPart *part = effect_part_ref_locked(texture_use_active(fence, 1));
    unlock();
    return part;
}

void vk_texture_effect_part_release(TextureEffectPart *part) { effect_part_unref(part); }

int vk_texture_effect_part_status(const TextureEffectPart *part, RcRegistryGraphicsStamp *stamp) {
    *stamp = (RcRegistryGraphicsStamp){0};
    if (!part) return -1;
    const uint32_t state = __atomic_load_n(&part->handover, __ATOMIC_ACQUIRE);
    if (state == TEXTURE_BATCH_ABANDONED) return -1;
    if (state != TEXTURE_BATCH_HANDED) return 0;
    *stamp = part->graphics;
    return __atomic_load_n(&part->completed, __ATOMIC_ACQUIRE) ? 2 : 1;
}

static int effect_part_known_unhanded(const void *opaque) {
    const TextureEffectPart *part = opaque;
    const uint32_t state = __atomic_load_n(&part->handover, __ATOMIC_ACQUIRE);
    return state == TEXTURE_BATCH_RECORDING || state == TEXTURE_BATCH_ABANDONED;
}

static int effect_part_known_handed(const void *opaque) {
    const TextureEffectPart *part = opaque;
    if (__atomic_load_n(&part->handover, __ATOMIC_ACQUIRE) != TEXTURE_BATCH_HANDED) return RC_EFFECT_PART_OPEN;
    return __atomic_load_n(&part->completed, __ATOMIC_ACQUIRE) ? RC_EFFECT_PART_COMPLETED : RC_EFFECT_PART_HANDED;
}

static RcRegistryGraphicsStamp effect_part_graphics_stamp(const void *opaque) {
    const TextureEffectPart *part = opaque;
    if (__atomic_load_n(&part->handover, __ATOMIC_ACQUIRE) != TEXTURE_BATCH_HANDED)
        return (RcRegistryGraphicsStamp){0};
    return part->graphics;
}

static void effect_part_retain(void *opaque) {
    TextureEffectPart *part = opaque;
    if (!__atomic_add_fetch(&part->refs, 1, __ATOMIC_RELAXED))
        rt_fatal("vk: recording part reference overflow");
}

static void effect_part_dispose(void *part, void *owner, int known_unhanded) {
    (void)owner;
    (void)known_unhanded;
    effect_part_unref(part);
}

uint64_t vk_texture_marked_effect_part(uint64_t fence) {
    if (!fence || fence != vk_exec_recording_fence()) return 0;
    lock();
    TextureUseBatch *batch = texture_use_active(fence, 1);
    const uint64_t id = batch ? batch->id : 0;
    unlock();
    return id;
}

uint64_t vk_texture_retain_effect_part(uint64_t fence) {
    if (!fence || fence != vk_exec_recording_fence()) return 0;
    lock();
    TextureUseBatch *batch = texture_use_active(fence, 1);
    TextureEffectPart *part = effect_part_ref_locked(batch);
    const uint64_t id = part ? batch->id : 0;
    unlock();
    if (part) resource_effects_retain_part_disposition(part, effect_part_retain,
        effect_part_known_unhanded, effect_part_known_handed,
        effect_part_graphics_stamp, part, effect_part_dispose);
    return id;
}
// Adopt the incoming reference, or share the reference already owned by this part.
static void texture_batch_adopt_native(TextureUseBatch *batch, VkNativeImageHold *hold) {
    TextureNativeUse *use = batch->native;
    while (use && use->hold != hold) use = use->next;
    if (use) vk_native_image_release(hold);
    else {
        if (texture_uses.native_nodes == TEXTURE_USE_LIMIT)
            rt_fatal("vk: recorded native image use capacity exhausted");
        use = malloc(sizeof *use);
        if (!use) rt_fatal("vk: allocating recorded native image use");
        *use = (TextureNativeUse){hold, batch->native};
        batch->native = use;
        texture_uses.native_nodes++;
        if (texture_uses.native_nodes > texture_uses.peak_native) texture_uses.peak_native = texture_uses.native_nodes;
    }
}

static VkNativeImageHold *texture_native_use_mapped(const tex_t *texture, VkImage image, uint64_t *batch_id,
        int mapped_only, VkNativeMappingQualification *qualification) {
    if (!vk_exec_recording_fence() || !nvn_gpu_only((uintptr_t)texture->mem)) return NULL;
    VkNativeMapping mapping;
    VkNativeMappingResult status = vk_native_mapping_probe(texture, &mapping);
    if (status != VK_NATIVE_MAP_OK && mapped_only) return NULL;
    if (qualification) *qualification = (VkNativeMappingQualification){.result = status, .pool = texture->pool,
        .flags = texture->pool_flags, .serial = texture->serial, .address = (uintptr_t)texture->mem,
        .offset = texture->off, .size = texture->L.size};
    VkNativeImageHold *hold = vk_native_image_acquire_mapping(image, &mapping, qualification);
    if (!hold) return NULL;
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
    texture_batch_adopt_native(batch, hold);
    *batch_id = batch->id;
    return hold;
}

static VkNativeImageHold *texture_native_use(const tex_t *texture, VkImage image, uint64_t *batch_id,
        int mapped_only, VkNativeMappingQualification *qualification) {
    return texture->d.target == NVN_TEXTURE_TARGET_2D ?
        texture_native_use_mapped(texture, image, batch_id, mapped_only, qualification) : NULL;
}

VkNativeImageHold *vk_texture_native_use_locked(int id, VkImage image, uint64_t *registration,
                                                uint64_t *serial, uint64_t *batch_id,
                                                VkNativeMappingQualification *qualification) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return NULL;
    const TexSlot *slot = &tslots[id];
    VkNativeImageHold *hold = texture_native_use(&slot->t, image, batch_id, 0, qualification);
    if (hold) {
        *registration = sinfo[id] >> 16;
        *serial = slot->t.serial;
    }
    return hold;
}

int vk_texture_plane_source_locked(int id) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return 0;
    const tex_t *texture = &tslots[id].t;
    return nvn_gpu_only((uintptr_t)texture->mem) && texture->d.target == NVN_TEXTURE_TARGET_2D &&
        texture->d.levels == 1;
}

static int texture_plane_disposition(const VkImagePlane *plane, uint64_t fence) {
    if (plane->completed) return 1;
    const TextureUseBatch *current = texture_use_active(fence, 0);
    if (current && current->id == plane->batch) return 1;
    for (const TextureUseBatch *batch = texture_uses.sealed_head; batch; batch = batch->next) {
        if (batch->id == plane->batch && batch->fence <= fence)
            return __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE) == TEXTURE_BATCH_HANDED;
    }
    return 0;
}

static RcRegistryNativeRecording texture_plane_active_recording(uint64_t fence) {
    const TextureUseBatch *batch = texture_use_active(fence, 0);
    return (RcRegistryNativeRecording){batch ? batch->id : 0, vk_exec_recording_command()};
}

void vk_texture_transfer_fact(VkImage image, RcRegistryPosition at, uint64_t fence,
                               VkTransferPlaneFact *out) {
    lock();
    const RcRegistryNativeRecording recording = texture_plane_active_recording(fence);
    vk_native_transfer_fact(image, at, recording, out);
    const uint64_t part = out->physical_version ? out->physical_part : out->plane_part;
    if (part) {
        if (out->physical_version ? out->physical_completed : out->plane_completed) out->fate = 4;
        else if (part == recording.part) out->fate = 1;
        else for (const TextureUseBatch *batch = texture_uses.sealed_head; batch; batch = batch->next)
            if (batch->id == part) {
                const uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
                out->fate = state == TEXTURE_BATCH_HANDED ? 3 : state == TEXTURE_BATCH_ABANDONED ? 5 : 2;
                break;
            }
    }
    unlock();
}

static int texture_plane_view_supported(const TexSlot *slot) {
    const view_t *view = &slot->v;
    return !slot->has_view || ((!view->set_format || view->format == slot->t.d.format) &&
        (!view->set_target || view->target == NVN_TEXTURE_TARGET_2D) &&
        (!view->set_levels || (!view->base_level && view->nlevels == 1)) &&
        (!view->set_layers || (!view->min_layer && view->nlayers == 1)));
}

int vk_texture_plane_dependency_locked(int id, RcRegistryPosition read, VkImagePlane *plane) {
    if (!vk_texture_plane_source_locked(id)) return 0;
    const TexSlot *slot = &tslots[id];
    VkNativeMapping mapped;
    return texture_plane_view_supported(slot) && vk_native_mapping_capture(&slot->t, &mapped) &&
        vk_native_plane_dependency(&mapped, slot->t.d.format, read, plane);
}

int vk_texture_plane_read_locked(int id, RcRegistryPosition read, uint64_t fence, VkImagePlane *plane,
                                 view_t *view, int *has_view) {
    if (!vk_texture_plane_source_locked(id)) return 0;
    const TexSlot *slot = &tslots[id];
    const tex_t *texture = &slot->t;
    if (!texture_plane_view_supported(slot)) return 0;
    *view = slot->v;
    *has_view = slot->has_view;
    VkNativeMapping mapped;
    if (!vk_native_mapping_capture(texture, &mapped) ||
        !vk_native_plane_find(&mapped, texture->d.format, read, plane) ||
        !texture_plane_disposition(plane, fence) ||
        !vk_texture_image_live_locked(&plane->recipe)) return 0;
    uint64_t batch = 0;
    if (!texture_native_use(texture, plane->recipe.image, &batch, 1, NULL)) return 0;
    if (!*has_view || !view->set_swizzle) {
        const nvn_texdesc *d = &texture->d;
        uint8_t sw[4] = {(uint8_t)d->swizzle_r, (uint8_t)d->swizzle_g, (uint8_t)d->swizzle_b, (uint8_t)d->swizzle_a};
        if (!(sw[0] | sw[1] | sw[2] | sw[3])) {
            sw[0] = NVN_TEXTURE_SWIZZLE_R; sw[1] = NVN_TEXTURE_SWIZZLE_G;
            sw[2] = NVN_TEXTURE_SWIZZLE_B; sw[3] = NVN_TEXTURE_SWIZZLE_A;
        }
        memcpy(view->swz, sw, sizeof sw);
        view->set_swizzle = 1;
        *has_view = 1;
    }
    return 1;
}

const VkTexImage *vk_texture_plane_load(const tex_t *texture, const view_t *view, int has_view,
                                        VkImageUsageFlags need, RcRegistryPosition read, uint64_t fence, VkImage expected,
                                        VkImagePlane *recorded, VkPlaneLoadDiagnosis *diagnosis) {
    if (diagnosis) diagnosis->reason = "original-recording-scope";
    if (!texture || !vk_native_plane_read_possible() || !rc_registry_position_valid(read) ||
        fence != vk_exec_recording_fence() || !nvn_gpu_only((uintptr_t)texture->mem)) return NULL;
    if (has_view && ((view->set_format && view->format != texture->d.format) ||
        (view->set_target && view->target != NVN_TEXTURE_TARGET_2D) ||
        (view->set_levels && (view->base_level || view->nlevels != 1)) ||
        (view->set_layers && (view->min_layer || view->nlayers != 1)))) {
        if (diagnosis) diagnosis->reason = "unresolved-authored-view";
        return NULL;
    }
    lock();
    const RcRegistryNativeRecording recording = expected ? texture_plane_active_recording(fence) : (RcRegistryNativeRecording){0};
    if (diagnosis) diagnosis->recording = recording;
    VkNativeMapping mapped;
    VkImagePlane plane;
    const VkTexImage *recipe = NULL;
    if (diagnosis) diagnosis->reason = "mapping-unavailable";
    if (vk_native_mapping_capture(texture, &mapped)) {
        if (diagnosis) {
            diagnosis->reason = "no-matching-plane";
            diagnosis->current = mapped.interval;
        }
        if (!vk_native_plane_find_checked(&mapped, texture->d.format, read, recording, &plane,
                diagnosis ? &diagnosis->failure : NULL)) goto out;
        if (diagnosis) diagnosis->reason = "different-selected-image-or-usage";
        if ((plane.recipe.usage & need) != need || (expected && plane.recipe.image != expected)) goto out;
        if (diagnosis) diagnosis->reason = "unhanded-or-replaced";
        if (!texture_plane_disposition(&plane, fence) || !vk_texture_image_live_locked(&plane.recipe)) goto out;
        uint64_t batch = 0;
        VkNativeImageHold *hold = texture_native_use(texture, plane.recipe.image, &batch, 1, NULL);
        recipe = vk_native_plane_recipe(hold, &plane);
        if (recipe && recorded) *recorded = plane;
        if (diagnosis) diagnosis->reason = recipe ? "retained" : "retain-refused";
    }
out:
    unlock();
    return recipe;
}

const VkTexImage *vk_texture_attachment_load(const tex_t *texture, const VkTexImage *chosen, RcRegistryPosition at,
    uint64_t fence, VkImagePlane *plane, RcRegistryNativeAttachment *version, uint64_t *read_part) {
    if (!texture || !chosen || !rc_registry_position_valid(at) || fence != vk_exec_recording_fence()) return NULL;
    lock();
    const VkTexImage *recipe = NULL;
    if (vk_texture_image_live_locked(chosen)) {
        uint64_t batch = 0;
        VkNativeImageHold *hold = texture_native_use(texture, chosen->image, &batch, 1, NULL);
        if (vk_native_plane_attachment_read(hold, chosen, at, (RcRegistryNativeRecording){batch, vk_exec_recording_command()},
                                            plane, version)) {
            recipe = vk_native_plane_recipe(hold, plane);
            if (recipe) *read_part = batch;
        }
    }
    unlock();
    return recipe;
}

static int texture_placed_recording_handed(uint64_t id, uint64_t scene, uint64_t fence) {
    for (const TextureUseBatch *part = texture_uses.sealed_head; part; part = part->next) {
        if (part->id != id) continue;
        return part->fence == scene && part->fence <= fence &&
            __atomic_load_n(&part->handover, __ATOMIC_ACQUIRE) == TEXTURE_BATCH_HANDED;
    }
    return 0;
}

const VkTexImage *vk_texture_placed_transfer_load(const tex_t *texture, const VkTexImage *chosen, RcRegistryPosition at,
        uint64_t fence, VkImagePlane *plane, RcRegistryNativeAttachment *version, uint64_t *read_part,
        int allow_opaque) {
    if (!texture || !chosen || !chosen->bound || !rc_registry_position_valid(at) || fence != vk_exec_recording_fence())
        return NULL;
    lock();
    const VkTexImage *selected = NULL;
    if (vk_texture_image_live_locked(chosen)) {
        uint64_t batch = 0;
        VkNativeImageHold *hold = texture_native_use(texture, chosen->image, &batch, 1, NULL);
        if (hold && vk_native_placed_transfer_version(hold, chosen, at, version,
                allow_opaque ? &selected : NULL, plane)) {
            const int active = batch == version->recording.part && vk_exec_recording_command() == version->recording.command;
            const int queued = version->completed || texture_placed_recording_handed(version->recording.part, version->output.scene, fence);
            if (active || queued) {
                int opaque = 0;
                selected = vk_native_placed_transfer_read(hold, chosen, at, version->version, queued, plane,
                    allow_opaque ? &opaque : NULL);
                if (opaque) {
                    version->version = 0;
                    version->initialized = (RcRegistryPosition){0};
                }
            }
        }
        if (selected) *read_part = batch;
    }
    unlock();
    return selected;
}

int vk_texture_transfer_custody_pair(const tex_t *texture, const VkTexImage *chosen,
        const VkImagePlane *source, uint64_t source_part, uint64_t fence, VkTransferCustodyPair *out) {
    if (!texture || !chosen || !source_part || fence != vk_exec_recording_fence()) return 0;
    lock();
    int ready = 0;
    TextureUseBatch *batch = texture_use_active(fence, 0);
    if (batch && batch->id == source_part && vk_texture_image_live_locked(chosen) &&
        native_texture_mapping_matches((const Tex *)chosen, texture)) {
        VkNativeImageHold *hold = vk_native_image_acquire(chosen->image);
        if (hold) {
            ready = vk_native_transfer_custody_pair(hold, chosen, source, out);
            if (ready) texture_batch_adopt_native(batch, hold);
            else vk_native_image_release(hold);
        }
    }
    unlock();
    return ready;
}

void vk_texture_attachment_written(VkImage image, uint64_t fence, int retained) {
    if (!retained) { vk_native_plane_attachment_discard(image); return; }
    const RcRegistryPosition read = vk_exec_resource_position();
    const RcRegistryPosition output = {read.scene, read.ordinal + 1};
    lock();
    vk_native_plane_attachment_update(image, output, texture_plane_active_recording(fence));
    unlock();
}

static const char *texture_placed_prepare_checked_locked(const tex_t *texture, const VkTexImage *image,
        uint64_t fence, int whole, int require_effect, VkImagePlaneWrite *out, uint64_t *part) {
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read) || (read.ordinal & 1) || fence != vk_exec_recording_fence()) return "recording-cut";
    const RcRegistryPosition output = {read.scene, read.ordinal | 1};
    if (part) {
        const TextureUseBatch *active = texture_use_active(fence, 0);
        *part = active ? active->id : 0;
    }
    VkNativeMapping mapping;
    if (!vk_native_mapping_capture(texture, &mapping)) return "original-mapping";
    if (require_effect) {
        const char *reason = vk_native_effect_plane_decline(mapping.interval, output);
        if (reason) return reason;
    }
    uint64_t batch = 0;
    VkImagePlane plane;
    VkNativeImageHold *hold = texture_native_use(texture, image->image, &batch, 1, NULL);
    if (part && batch) *part = batch;
    if (!hold) return "carrier-hold";
    if (!vk_native_placed_plane_prepare(hold, texture, image, &plane)) return "placement-receipt";
    RcRegistryNativeAttachment prior;
    if (!whole && !vk_native_plane_attachment_read(hold, image, read,
            (RcRegistryNativeRecording){batch, vk_exec_recording_command()}, &plane, &prior)) return "previous-version";
    if (require_effect && !resource_effects_image_prepare_intervals((uint64_t)(uintptr_t)image->image, &plane.interval, 1))
        return "actual-declaration";
    *out = (VkImagePlaneWrite){.plane = plane, .native = hold, .output = output, .batch = batch, .preserves = !whole};
    return NULL;
}

static int texture_placed_prepare_locked(const tex_t *texture, const VkTexImage *image, uint64_t fence, int whole,
                                         int require_effect, VkImagePlaneWrite *out) {
    return texture_placed_prepare_checked_locked(texture, image, fence, whole, require_effect, out, NULL) == NULL;
}

static int texture_placed_inline_initialize_locked(Tex *e, int cleared) {
    VkImagePlaneWrite written;
    return texture_placed_prepare_locked(&e->t, &e->pub, vk_exec_recording_fence(), 1, 0, &written) &&
        (cleared ? vk_native_placed_seed(&written) : vk_native_placed_layout_issued(&written));
}

const char *vk_texture_placed_attachment_written(const tex_t *texture, const VkTexImage *image,
                                                 uint64_t fence, uint64_t *part) {
    VkImagePlaneWrite directed;
    VkPlacedLayout layout;
    lock();
    const char *reason = texture_placed_prepare_checked_locked(texture, image, fence, 1, 1, &directed, part);
    if (!reason) {
        if (!vk_native_placed_layout_current(directed.native, image, &layout)) reason = "established-layout";
        else {
            const int active = layout.at.recording.part == directed.batch &&
                layout.at.recording.command == vk_exec_recording_command();
            if (!active && !layout.completed &&
                !texture_placed_recording_handed(layout.at.recording.part, layout.at.initialized.scene, fence))
                reason = "layout-handoff";
            else reason = vk_native_placed_attachment_issued(&directed, layout);
        }
    }
    unlock();
    return reason;
}

int vk_texture_placed_discard(const tex_t *texture, const VkTexImage *image, uint64_t fence) {
    VkImagePlaneWrite discarded;
    lock();
    const int recorded = texture_placed_prepare_locked(texture, image, fence, 1, 0, &discarded) &&
        vk_native_placed_layout_issued(&discarded);
    unlock();
    return recorded;
}

int vk_texture_plane_preserve_prepare(const tex_t *texture, const VkTexImage *image, VkImageSubresourceRange range,
                                      uint64_t fence, VkImagePlaneWrite *out) {
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!texture || !image || !rc_registry_position_valid(read) || (read.ordinal & 1) ||
        fence != vk_exec_recording_fence() || range.aspectMask != image->aspect || range.baseMipLevel ||
        range.levelCount != 1 || range.baseArrayLayer || range.layerCount != 1) return 0;
    if (image->bound) {
        lock();
        const int retained = texture_placed_prepare_locked(texture, image, fence, 0, 1, out);
        unlock();
        return retained;
    }
    VkNativeMapping mapped;
    VkImagePlane plane;
    lock();
    uint64_t batch = 0;
    const RcRegistryPosition output = {read.scene, read.ordinal | 1};
    const uint64_t native = (uint64_t)(uintptr_t)image->image;
    const RcRegistryNativeRecording recording = texture_plane_active_recording(fence);
    int ready = vk_native_mapping_capture(texture, &mapped) &&
        vk_native_plane_find_checked(&mapped, texture->d.format, read, recording, &plane, NULL) && plane.recipe.image == image->image &&
        texture_plane_disposition(&plane, fence) && vk_native_effect_plane_check(mapped.interval, output) &&
        resource_effects_image_prepare_intervals(native, &mapped.interval, 1);
    VkNativeImageHold *hold = ready ? texture_native_use(texture, image->image, &batch, 1, NULL) : NULL;
    if (hold) *out = (VkImagePlaneWrite){.plane = plane, .native = hold, .output = output, .batch = batch, .preserves = 1};
    unlock();
    return hold != NULL;
}

#include "vk_compute_storage_texture.inc"

int vk_texture_plane_storage_prepare(int id, VkImage image, VkImageSubresourceRange range, uint64_t fence,
                                     VkImagePlaneWrite *out) {
    tex_t original;
    VkImagePlane selected;
    int found = 0;
    lock();
    if (vk_texture_plane_source_locked(id)) {
        original = tslots[id].t;
        VkNativeMapping mapped;
        const RcRegistryPosition read = vk_exec_resource_position();
        found = vk_native_mapping_capture(&original, &mapped) &&
            vk_native_plane_find(&mapped, original.d.format, read, &selected) && selected.recipe.image == image &&
            (selected.recipe.usage & VK_IMAGE_USAGE_STORAGE_BIT) && texture_plane_disposition(&selected, fence);
    }
    unlock();
    return found && vk_texture_plane_preserve_prepare(&original, &selected.recipe, range, fence, out);
}

int vk_texture_plane_clear_prepare(const tex_t *texture, const VkTexImage *image, VkImageSubresourceRange range,
                                   uint64_t fence, VkImagePlaneWrite *out) {
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!image || !image->image || !texture || !nvn_gpu_only((uintptr_t)texture->mem) ||
        !rc_registry_position_valid(read) || (read.ordinal & 1) || fence != vk_exec_recording_fence() ||
        range.aspectMask != image->aspect || range.baseMipLevel || range.levelCount != 1 ||
        range.baseArrayLayer || range.layerCount != 1 || image->levels != 1 || image->layers != 1) return 0;
    if (image->bound) {
        lock();
        const int retained = texture_placed_prepare_locked(texture, image, fence, 1, 1, out);
        unlock();
        return retained;
    }
    lock();
    uint64_t batch = 0;
    VkNativeImageHold *hold = texture_native_use(texture, image->image, &batch, 1, NULL);
    VkNativeImageFact actual;
    VkImagePlane plane;
    const uint64_t native = (uint64_t)(uintptr_t)image->image;
    const RcRegistryPosition output = {read.scene, read.ordinal | 1};
    int ready = hold && vk_native_image_fact(hold, &actual, NULL) &&
        vk_native_effect_plane_check(actual.placement.original.interval, output) &&
        resource_effects_image_prepare_intervals(native, &actual.placement.original.interval, 1) &&
        vk_native_plane_acquire(hold, texture, image, &plane);
    if (ready) *out = (VkImagePlaneWrite){.plane = plane, .native = hold,
                                         .output = {read.scene, read.ordinal | 1}, .batch = batch};
    unlock();
    return ready;
}

int vk_texture_plane_copy_prepare(const tex_t *texture, const VkTexImage *image, VkImageSubresourceRange range,
    const VkImagePlane *source, int source_projected, int whole, uint64_t fence, VkImagePlaneWrite *out, int *projected) {
    const RcRegistryPosition read = vk_exec_resource_position();
    VkNativeMapping mapped;
    if (!source || !source->owner.id || !image || source->recipe.image == image->image ||
        !rc_registry_position_valid(read) || (read.ordinal & 1) || fence != vk_exec_recording_fence() ||
        !vk_native_mapping_capture(texture, &mapped) || !rc_range_valid(source->interval.range) ||
        !rc_range_valid(mapped.interval.range)) return 0;
    const RcSourceRange src = source->interval.range, dst = mapped.interval.range;
    if (src.backing == dst.backing && src.offset < dst.offset + dst.size && dst.offset < src.offset + src.size) return 0;
    if (image->bound) {
        *projected = 0;
        lock();
        const int retained = texture_placed_prepare_locked(texture, image, fence, whole, 1, out);
        unlock();
        return retained;
    }
    *projected = source_projected && (whole ?
        vk_texture_plane_clear_prepare(texture, image, range, fence, out) :
        vk_texture_plane_preserve_prepare(texture, image, range, fence, out));
    if (*projected) return 1;

    lock();
    uint64_t batch = 0;
    VkNativeImageHold *hold = texture_native_use(texture, image->image, &batch, 1, NULL);
    VkImagePlane plane;
    const RcRegistryNativeRecording recording = {batch, vk_exec_recording_command()};
    RcRegistryNativeAttachment prior;
    int ready = hold && vk_native_plane_acquire(hold, texture, image, &plane) &&
        plane.interval.mapping == mapped.interval.mapping && plane.interval.address == mapped.interval.address &&
        rc_range_equal(plane.interval.range, mapped.interval.range) &&
        (whole || vk_native_plane_attachment_read(hold, image, read, recording, &plane, &prior));
    if (ready) *out = (VkImagePlaneWrite){.plane = plane, .native = hold, .output = {read.scene, read.ordinal | 1},
                                         .batch = batch, .preserves = !whole};
    unlock();
    return ready;
}

int vk_texture_plane_issued(const VkImagePlaneWrite *write, unsigned opcode) {
    RcRegistryPosition issued = vk_exec_resource_position();
    issued.ordinal |= 1;
    if (!write->native || rc_registry_position_compare(issued, write->output) || !vk_native_plane_write(write))
        return 0;
    if (write->plane.recipe.bound) return 1;
    vk_native_plane_watch_seed(write, opcode);
    if (rt_knob("NATIVE_CUSTODY_LOG", "0")) {
        const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
        const uint64_t window = frame / 120 + 1;
        static uint64_t reported[OP_COUNT_];
        if (opcode < OP_COUNT_ &&
            __atomic_exchange_n(&reported[opcode], window, __ATOMIC_RELAXED) != window)
            rt_log("resource-core image-plane issued role=%s opcode=%u scene=%llu ordinal=%llu part=%llu "
                   "birth=%llu owner=%llu image=%#llx format=%u mapping=%llu backing=%llu width=%u height=%u",
                   write->preserves ? "preserve" : "initialize", opcode,
                   (unsigned long long)write->output.scene, (unsigned long long)write->output.ordinal,
                   (unsigned long long)write->batch, (unsigned long long)write->plane.birth,
                   (unsigned long long)write->plane.owner.id, (unsigned long long)(uintptr_t)write->plane.recipe.image,
                   write->plane.recipe.format, (unsigned long long)write->plane.interval.mapping,
                   (unsigned long long)write->plane.interval.range.backing, write->plane.recipe.width,
                   write->plane.recipe.height);
    }
    return 1;
}

void vk_texture_native_clear(const tex_t *texture, VkImage image, uint64_t fence, RcRegistryPosition at) {
    if (!rc_registry_position_valid(at) || fence != vk_exec_recording_fence()) return;
    lock();
    VkNativeImageIssue clear = {.position = at, .fence = fence};
    VkNativeImageHold *hold = texture_native_use(texture, image, &clear.batch, 1, NULL);
    if (hold) vk_native_image_guest_clear(hold, &clear);
    unlock();
}

int vk_texture_native_content_active_locked(uint64_t fence) {
    TextureUseBatch *batch = texture_use_active(fence, 0);
    for (const TextureNativeUse *use = batch ? batch->native : NULL; use; use = use->next) {
        VkNativeImageFact fact;
        if (vk_native_image_fact(use->hold, &fact, NULL) && fact.content_image.image && fact.producer.batch == batch->id)
            return 1;
    }
    return 0;
}

int vk_texture_native_content_select_locked(int id, RcRegistryPosition read, uint64_t fence,
                                            VkNativeImageFact *selected, view_t *view, int *has_view,
                                            VkNativeEffectResult *status) {
    *status = VK_NATIVE_EFFECT_NO_EXACT_WRITER;
    if (id < 0 || id >= ntslots || !tslots[id].used || !rc_registry_position_valid(read) || (read.ordinal & 1)) return 0;
    TextureUseBatch *batch = texture_use_active(fence, 0);
    if (!batch || !batch->native) return 0;
    const TexSlot *slot = &tslots[id];
    const tex_t *texture = &slot->t;
    VkNativeMapping current;
    if (!vk_native_mapping_capture(texture, &current)) return 0;
    *view = slot->v;
    *has_view = slot->has_view;
    if (*has_view && ((view->set_format && view->format != texture->d.format) ||
        (view->set_target && view->target != NVN_TEXTURE_TARGET_2D) ||
        (view->set_levels && (view->base_level || view->nlevels != 1)) ||
        (view->set_layers && (view->min_layer || view->nlayers != 1)))) return 0;
    int found = 0;
    for (const TextureNativeUse *use = batch->native; use; use = use->next) {
        VkNativeImageFact fact;
        if (!vk_native_image_fact(use->hold, &fact, NULL) || !fact.content_image.image || fact.content_image.gone ||
            fact.content_serial != texture->serial || fact.producer.batch != batch->id || fact.producer.fence != fence ||
            fact.content_image.width != texture->d.width || fact.content_image.height != texture->d.height ||
            !vk_native_mapping_equal(&current, &fact.placement.original) ||
            rc_registry_position_compare(fact.producer.position, fact.last_effect) != 0 ||
            rc_registry_position_compare(fact.producer.position, read) >= 0 ||
            !vk_texture_image_live_locked(&fact.content_image)) continue;
        RcRegistryPosition seed = fact.producer_clear.position, written = fact.producer.position, end = read;
        seed.ordinal |= 1;
        written.ordinal |= 1;
        end.ordinal |= 1;
        *status = vk_native_effect_check(current.interval.range, seed, end, written,
                                         fact.content_image.image, fact.content_slot);
        if (found) *status = VK_NATIVE_EFFECT_CONFLICT;
        if (*status != VK_NATIVE_EFFECT_READY) return 0;
        *selected = fact;
        found = 1;
    }
    return found;
}

// One hold per physical generation in the exact recorder part. Queue completion and known-unhanded
// cancellation settle it via the same part that owns ordinary image uses.
static uint64_t texture_sampler_publication_use_locked(VkSamplerSetLease *lease, const TextureImagePublication *sealed_images) {
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
    if (!batch) rt_fatal("vk: sampler set used outside an active recording");
    TextureSamplerUse *use = batch->samplers;
    while (use && use->lease != lease) use = use->next;
    if (!use) {
        use = malloc(sizeof *use);
        if (!use) rt_fatal("vk: out of memory for sampler set recording use");
        *use = (TextureSamplerUse){lease, sealed_images, batch->samplers};
        batch->samplers = use;
        __atomic_add_fetch(&lease->users, 1, __ATOMIC_RELEASE);
    } else if (use->sealed_images != sealed_images) rt_fatal("vk: changing an admitted pooled image manifest");
    return batch->id;
}

#include "vk_native_output_texture.inc"

uint64_t vk_regular_buffer_current_part(uint64_t fence) {
    if (!fence || fence != vk_exec_recording_fence()) return 0;
    lock();
    const TextureUseBatch *batch = texture_use_active(fence, 0);
    const uint64_t part = batch ? batch->id : 0;
    unlock();
    return part;
}

uint64_t vk_regular_buffer_part_use(uint64_t fence, void *storage, VkRegularBufferStorage kind, VkBuffer buffer) {
    lock();
    TextureUseBatch *batch = texture_use_active(fence, 1);
    if (!storage || !batch) rt_fatal("vk: regular buffer issued without recorded storage custody");
    RegularBufferBatchUse *use = batch->buffers;
    while (use && (use->storage != storage || use->kind != kind || use->buffer != buffer)) use = use->next;
    if (!use) {
        use = malloc(sizeof *use);
        if (!use) rt_fatal("vk: out of memory for regular buffer recording custody");
        vk_regular_buffer_storage_retain(storage, kind);
        *use = (RegularBufferBatchUse){.next = batch->buffers, .storage = storage, .kind = kind, .buffer = buffer};
        batch->buffers = use;
    }
    uint64_t part = batch->id;
    unlock();
    return part;
}

uint64_t vk_regular_buffer_execute_use(void *storage, VkRegularBufferStorage kind, VkBuffer buffer) {
    return vk_regular_buffer_part_use(vk_exec_recording_fence(), storage, kind, buffer);
}

static void regular_buffer_batch_release(TextureUseBatch *batch) {
    int trace = batch->buffers && vk_regular_buffer_trace();
    for (RegularBufferBatchUse *use = batch->buffers; use;) {
        RegularBufferBatchUse *next = use->next;
        static unsigned traced;
        if (trace && traced++ < 512) {
            uint32_t disposition = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
            rt_log("resource-core regular-buffer retire scene=%llu part=%llu buffer=%p kind=%u disposition=%s",
                (unsigned long long)batch->fence, (unsigned long long)batch->id, (void *)use->buffer,
                (unsigned)use->kind, disposition == TEXTURE_BATCH_HANDED ? "completed" : "canceled");
        }
        vk_regular_buffer_storage_release(use->storage, use->kind);
        free(use);
        use = next;
    }
}

static void texture_sampler_uses_release(TextureUseBatch *batch) {
    for (TextureSamplerUse *use = batch->samplers; use;) {
        TextureSamplerUse *next = use->next;
        if (vk_sampler_publication_trace()) {
            static uint32_t traced;
            if (traced++ < 256) {
                uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
                rt_log("resource-core sampler-pool retire set_gen=%llu scene=%llu part=%llu disposition=%s",
                    (unsigned long long)use->lease->generation, (unsigned long long)batch->fence,
                    (unsigned long long)batch->id, state == TEXTURE_BATCH_HANDED ? "completed" : "canceled");
            }
        }
        __atomic_sub_fetch(&use->lease->users, 1, __ATOMIC_ACQ_REL);
        free(use);
        use = next;
    }
    batch->samplers = NULL;
}

static void texture_native_uses_release(TextureUseBatch *batch) {
    effect_part_unref(batch->effect_part);
    regular_buffer_batch_release(batch);
    texture_output_uses_release(batch);
    texture_sampler_uses_release(batch);
    for (TextureNativeUse *use = batch->native; use;) {
        TextureNativeUse *next = use->next;
        uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
        vk_native_plane_finish(use->hold, batch->id, state == TEXTURE_BATCH_HANDED);
        vk_native_image_release(use->hold);
        free(use);
        texture_uses.native_nodes--;
        use = next;
    }
}

static void content_use(Tex *e) {
    if (!e || !e->material || !e->material->ready || !e->material->resident.instance) return;
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
    if (batch) texture_batch_insert(batch, e->material->resident.instance, NULL);
}

#include "vk_copy_buffer_image.h"

VkTransferImageRead vk_texture_transfer_image_use(const VkTexImage *selected, uint64_t fence) {
    VkTransferImageRead read = {.origin = "none", .reason = "recording"};
    if (!fence || fence != vk_exec_recording_fence() || !vk_exec_recording_command() ||
        !selected || !selected->image) return read;
    lock();
    Tex *e = nvn_hm_get(&by_addr, &selected->addr);
    while (e && &e->pub != selected) e = e->next_at;
    if (!e || e->pub.gone) read.reason = "retired";
    else if (e->pub.bound || e->bound_to) read.reason = "placed-alias";
    else {
        TextureMaterialInstance *material = content_use_image_find(e->pub.image);
        read.serial = e->t.serial;
        read.writer_fence = e->wr_fence;
        // A pending refresh owns different bytes. The ordinary resolver prepares it before the copy.
        if (from_storage(e) && !e->pub.gpu_owned && (!e->uploaded || e->up_retry))
            read.reason = "refresh-incomplete";
        else if (!material && (!e->alloc || e->sfill)) read.reason = "allocation-unproved";
        else {
            TextureUseBatch *batch = texture_use_active(fence, 1);
            if (material) {
                texture_batch_insert(batch, material, NULL);
                read.owner = material->value.id;
                read.origin = "material";
            } else {
                // init_image and the copy recorder establish GENERAL for this independent allocation.
                // Keep the exact native incarnation, including opaque pixels, through part retirement.
                VkNativeImageHold *hold = vk_native_image_acquire_owned(e->pub.image);
                VkNativeImageFact fact;
                if (!vk_native_image_fact(hold, &fact, NULL)) rt_fatal("vk: missing transfer image owner");
                texture_batch_adopt_native(batch, hold);
                read.owner = fact.generation;
                read.origin = "selected-native";
            }
            read.image = e->pub.image;
            read.part = batch->id;
            read.reason = "ready";
        }
    }
    unlock();
    return read;
}

void vk_texture_use_images(const VkImage *images, size_t count) {
    lock();
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), count != 0);
    for (size_t i = 0; batch && i < count; ++i) {
        TextureMaterialInstance *instance = content_use_image_find(images[i]);
        if (instance) texture_batch_insert(batch, instance, NULL);
    }
    unlock();
}
TextureImagePublication *vk_texture_publication_create(const VkImage *images, size_t count,
                                                       const TextureImagePublication *previous) {
    RWT_REGION_CALL(RWT_REGION_PUBLICATION_LOCK, lock());
    if (texture_uses.publications == TEXTURE_PUBLICATION_LIMIT)
        rt_fatal("vk: material descriptor-publication capacity exhausted");
    TextureImagePublication *publication = calloc(1, sizeof *publication);
    if (!publication) rt_fatal("vk: allocating material descriptor publication");
    texture_uses.publications++;
    {
        RWT_REGION(work_create, RWT_REGION_PUBLICATION_CREATE);
        for (size_t i = 0; i < count; ++i) {
            TextureMaterialInstance *instance = content_use_image_find(images[i]);
            if (!instance) continue; // Nonordinary images retain their existing backend ownership.
            TextureUseNode *old = previous ? texture_use_find(previous->buckets, instance) : NULL;
            texture_use_insert(&publication->head, publication->buckets, instance, old ? &old->use : NULL);
        }
    }
    unlock();
    return publication;
}
TextureImagePublication *vk_texture_publication_create_indexed(uint32_t entry_limit) {
    if (!entry_limit || entry_limit > UINT32_MAX / 2)
        rt_fatal("vk: invalid indexed publication extent");
    TextureImagePublication *publication = vk_texture_publication_create(NULL, 0, NULL);
    publication->entry_limit = entry_limit;
    return publication;
}
static uint32_t texture_publication_entry_at(const TextureImagePublication *publication, uint32_t index) {
    uint32_t mask = publication->entry_capacity - 1;
    uint32_t at = texture_use_hash(index, mask);
    while (texture_publication_entry_live(&publication->entries[at]) && publication->entries[at].index != index) at = (at + 1) & mask;
    return at;
}
static void texture_publication_entry_reserve(TextureImagePublication *publication) {
    if (publication->entry_count < publication->entry_capacity / 2) return;
    uint32_t capacity = publication->entry_capacity ? publication->entry_capacity * 2 : 16;
    if (capacity < publication->entry_capacity || (size_t)capacity > SIZE_MAX / sizeof(TexturePublicationEntry))
        rt_fatal("vk: indexed publication capacity overflow");
    TexturePublicationEntry *entries = calloc(capacity, sizeof *entries);
    if (!entries) rt_fatal("vk: allocating indexed material publication");
    TexturePublicationEntry *old = publication->entries;
    uint32_t old_capacity = publication->entry_capacity;
    publication->entries = entries; publication->entry_capacity = capacity;
    for (uint32_t i = 0; i < old_capacity; ++i) if (texture_publication_entry_live(&old[i]))
        entries[texture_publication_entry_at(publication, old[i].index)] = old[i];
    free(old);
}
static void texture_publication_entry_remove(TextureImagePublication *publication, uint32_t at) {
    uint32_t mask = publication->entry_capacity - 1, hole = at;
    publication->entry_count--;
    // Close the probe chain without tombstones; repeated replacement cannot force a whole-table cleanup.
    for (uint32_t next = (at + 1) & mask; texture_publication_entry_live(&publication->entries[next]); next = (next + 1) & mask) {
        uint32_t home = texture_use_hash(publication->entries[next].index, mask);
        if (((next - home) & mask) >= ((hole - home) & mask)) {
            publication->entries[hole] = publication->entries[next]; hole = next;
        }
    }
    publication->entries[hole] = (TexturePublicationEntry){0};
}
static void texture_publication_use_remove(TextureImagePublication *publication, TextureUseNode *node) {
    if (node->publication_refs) rt_fatal("vk: removing a referenced material publication");
    if (node->use.instance->upload_sequence && node->use.instance->upload_sequence == publication->required_upload)
        publication->upload_max_dirty = 1;
    unsigned at = texture_use_hash(node->use.instance->value.id, TEXTURE_USE_BUCKETS - 1);
    TextureUseNode **link = &publication->buckets[at];
    while (*link && *link != node) link = &(*link)->hash_next;
    if (!*link) rt_fatal("vk: indexed publication lost its material hold");
    *link = node->hash_next;
    if (node->prev) node->prev->next = node->next; else publication->head = node->next;
    if (node->next) node->next->prev = node->prev;
    texture_use_unlink(node);
    texture_material_require(texture_material_use_cancel(&node->use));
    free(node); texture_uses.nodes--;
}
#include "texture_table_view_hold.inc"

static void texture_publication_native_updates(TextureImagePublication *publication) {
    while (publication->pending_native) {
        TexturePublicationNative *pending = publication->pending_native;
        publication->pending_native = pending->next;
        vk_native_image_release(pending->hold);
        free(pending);
    }
}

static void texture_publication_update_selected(TextureImagePublication *publication, uint32_t entry,
                                                 VkImage image, const VkTextureTableViewHold *held) {
    if (!publication || !publication->entry_limit || entry >= publication->entry_limit ||
        (held && !vk_native_image_hold_matches(held->native, image)))
        rt_fatal("vk: invalid indexed publication update");
    lock();
    const TextureMaterialUse *captured = held && held->material ? &held->material->use : NULL;
    // A named descriptor already selected its source and typed view at its authored cut. A later live
    // image-map association can represent a different owner of the same image and cannot select this use.
    TextureMaterialInstance *instance = captured ? captured->instance : NULL;
    if (!held && image) instance = content_use_image_find(image);
    uint32_t at = publication->entry_capacity ? texture_publication_entry_at(publication, entry) : 0;
    TexturePublicationEntry old = publication->entry_capacity ? publication->entries[at] : (TexturePublicationEntry){0};
    VkNativeImageHold *native = held && !captured ? held->native : NULL;
    if (!held && !instance && old.native && old.image == image) native = old.native;
    if (native != old.native) vk_native_image_retain(native);
    if ((old.use ? old.use->use.instance : NULL) == instance && old.native == native) { unlock(); return; }
    publication->negative_native_retirement = 0;

    TextureUseNode *replacement = NULL;
    int published = instance || native;
    int had_entry = texture_publication_entry_live(&old);
    if (published && !had_entry) {
        if (publication->entry_count == publication->entry_limit)
            rt_fatal("vk: indexed publication exceeds its descriptor extent");
        texture_publication_entry_reserve(publication);
        at = texture_publication_entry_at(publication, entry);
        publication->entry_count++;
    }
    if (instance) {
        if (old.use && old.use->use.instance == instance) replacement = old.use;
        else {
            replacement = texture_use_insert(&publication->head, publication->buckets, instance, captured);
            if (replacement->publication_refs == UINT32_MAX) rt_fatal("vk: material publication reference overflow");
            replacement->publication_refs++;
            if (instance->upload_sequence > publication->required_upload)
                publication->required_upload = instance->upload_sequence;
            TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 0);
            if (batch && publication->last_batch == batch->id)
                texture_batch_insert(batch, instance, &replacement->use);
        }
    }
    if (published) publication->entries[at] = (TexturePublicationEntry){entry, replacement, image, native};
    else if (had_entry) texture_publication_entry_remove(publication, at);
    if (old.use && old.use != replacement && !--old.use->publication_refs && !old.use->publication_pending) {
        old.use->publication_pending = 1;
        old.use->publication_pending_next = publication->pending;
        publication->pending = old.use;
    }
    if (old.native && old.native != native) {
        TexturePublicationNative *pending = malloc(sizeof *pending);
        if (!pending) rt_fatal("vk: retaining old native descriptor image until update");
        *pending = (TexturePublicationNative){old.native, publication->pending_native};
        publication->pending_native = pending;
    }
    unlock();
}

void vk_texture_publication_update(TextureImagePublication *publication, uint32_t entry, VkImage image) {
    texture_publication_update_selected(publication, entry, image, NULL);
}

void vk_texture_publication_update_table(TextureImagePublication *publication, uint32_t entry, VkImage image,
                                          const VkTextureTableViewHold *held) {
    if (!!image != !!held) rt_fatal("vk: named descriptor publication lost its selected view owner");
    texture_publication_update_selected(publication, entry, image, held);
}

void vk_texture_publication_commit_updates(TextureImagePublication *publication) {
    if (!publication || !publication->entry_limit) rt_fatal("vk: invalid indexed publication commit");
    lock();
    texture_publication_native_updates(publication);
    while (publication->pending) {
        TextureUseNode *node = publication->pending;
        publication->pending = node->publication_pending_next;
        node->publication_pending_next = NULL; node->publication_pending = 0;
        if (!node->publication_refs) texture_publication_use_remove(publication, node);
    }
    if (publication->upload_max_dirty) {
        uint64_t latest = 0;
        for (const TextureUseNode *node = publication->head; node; node = node->next) {
            const uint64_t sequence = node->use.instance->upload_sequence;
            if (sequence > latest) latest = sequence;
        }
        publication->required_upload = latest;
        publication->upload_max_dirty = 0;
    }
    unlock();
}
#include "selected_native_sample.inc"

static TextureUseBatch *texture_publication_use_locked(TextureImagePublication *publication, int create_batch) {
    RWT_REGION(work_use, RWT_REGION_PUBLICATION_USE);
    // An indexed set can acquire its first material after an earlier draw used the empty set. Remember that real
    // batch too, so the later descriptor update captures its incoming instance before the set can reach the GPU.
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(),
        create_batch || publication->head || publication->entry_limit || publication->direct_native);
    if (batch && publication->last_batch != batch->id) {
        for (TextureUseNode *p = publication->head; p; p = p->next)
            texture_batch_insert(batch, p->use.instance, &p->use);
        direct_native_packet_use(publication, batch);
        publication->last_batch = batch->id;
    }
    return batch;
}
uint64_t vk_sampler_publication_use(TextureImagePublication *images, VkSamplerSetLease *lease, int sealed_images) {
    lock();
    // The combined named set cannot be rewritten or destroyed while the recorder owns its lease.
    // That publication already retains the exact material of every projected view.
    if (!sealed_images) texture_publication_use_locked(images, 0);
    uint64_t part = texture_sampler_publication_use_locked(lease, sealed_images ? images : NULL);
    unlock();
    return part;
}

void vk_texture_publication_use(TextureImagePublication *publication) {
    if (!publication) return;
    RWT_REGION_CALL(RWT_REGION_PUBLICATION_LOCK, lock());
    texture_publication_use_locked(publication, 0);
    unlock();
}
// Descriptor pools retain the union of their published instances until their completion owner releases them.
// Extending that union also captures new entries for this recording segment; unchanged entries are hash lookups.
void vk_texture_publication_add_and_use(TextureImagePublication *publication, const VkImage *images, size_t count) {
    if (!publication) return;
    if (publication->entry_limit) rt_fatal("vk: indexed publication used as an unindexed descriptor union");
    lock();
    TextureUseBatch *batch = texture_publication_use_locked(publication, count != 0);
    for (size_t i = 0; i < count; ++i) {
        if (!images[i]) continue;
        TextureMaterialInstance *instance = content_use_image_find(images[i]);
        if (!instance) continue;
        TextureUseNode *previous_head = publication->head;
        TextureUseNode *published = texture_use_insert(&publication->head, publication->buckets, instance, NULL);
        if (previous_head != publication->head) publication->negative_native_retirement = 0;
        // The active batch already owns all earlier publication entries. Only an insertion adds a new use.
        if (batch && previous_head != publication->head)
            texture_batch_insert(batch, instance, &published->use);
    }
    unlock();
}
static void texture_use_nodes_cancel(TextureUseNode *head) {
    while (head) {
        TextureUseNode *next = head->next;
        texture_use_unlink(head);
        texture_material_require(texture_material_use_cancel(&head->use));
        free(head); texture_uses.nodes--; head = next;
    }
}
// Pressure recovery asks about dormant descriptor manifests, not active scene captures. A queued physical
// instance has already lost its material residency and is waiting only for actual lifetime obligations.
static void texture_publication_retirement_note(int reused, uint32_t capacity) {
    if (!route_cadence_on) return;
    static uint64_t calls, reuse, skipped_slots, reported;
    ++calls;
    if (reused) ++reuse, skipped_slots += capacity;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (reported == frame / 120 + 1) return;
    reported = frame / 120 + 1;
    rt_log("resource-core publication retirement frame=%llu checks=%llu cached_negative=%llu skipped_native_slots=%llu",
        (unsigned long long)frame, (unsigned long long)calls, (unsigned long long)reuse,
        (unsigned long long)skipped_slots);
}

int vk_texture_publication_has_retired(TextureImagePublication *publication) {
    if (!publication) return 0;
    lock();
    const uint64_t native = vk_native_image_retirement_serial();
    const uint64_t material = material_ledger.retirement_serial;
    // Native mutations serialize the serial with flags under their own lock. The texture
    // lock covers the material queue and publication membership for both observations.
    if (native && native == publication->negative_native_retirement &&
        material != UINT64_MAX && material == publication->negative_material_retirement) {
        texture_publication_retirement_note(1, publication->entry_capacity);
        unlock();
        return 0;
    }
    texture_publication_retirement_note(0, 0);
    int retired = 0;
    for (TextureUseNode *p = publication->head; p; p = p->next)
        if (p->use.instance->queued) { retired = 1; break; }
    for (uint32_t i = 0; !retired && i < publication->entry_capacity; i++) {
        const VkNativeImageHold *hold = publication->entries[i].native;
        if (hold) retired = vk_native_image_hold_retired(hold);
    }
    // A moving native observation can still drive the old full-scan result but cannot certify a negative.
    if (!retired && native && material != UINT64_MAX && native == vk_native_image_retirement_serial()) {
        publication->negative_native_retirement = native;
        publication->negative_material_retirement = material;
    }
    unlock();
    return retired;
}
static int texture_publication_entry_retired(const TexturePublicationEntry *entry) {
    return (entry->use && entry->use->use.instance->queued) || vk_native_image_hold_retired(entry->native);
}

uint32_t vk_texture_publication_retire_indexed(TextureImagePublication *publication, uint64_t *repair) {
    if (!publication || !publication->entry_limit || !repair)
        rt_fatal("vk: invalid dormant descriptor repair");
    lock();
    if (publication->pending || publication->pending_native)
        rt_fatal("vk: retiring a descriptor publication with buffered writes");
    // Snapshot by descriptor index before removals move entries along their probe chains.
    for (uint32_t i = 0; i < publication->entry_capacity; ++i) {
        const TexturePublicationEntry *entry = &publication->entries[i];
        if (texture_publication_entry_retired(entry))
            repair[entry->index / 64] |= UINT64_C(1) << (entry->index % 64);
    }
    uint32_t removed = 0;
    for (uint32_t word = 0; word < (publication->entry_limit + 63) / 64; ++word) {
        for (uint64_t dirty = repair[word]; dirty && publication->entry_count; dirty &= dirty - 1) {
            const uint32_t index = word * 64 + (uint32_t)__builtin_ctzll(dirty);
            const uint32_t at = texture_publication_entry_at(publication, index);
            const TexturePublicationEntry old = publication->entries[at];
            if (!texture_publication_entry_live(&old) || !texture_publication_entry_retired(&old)) continue;
            texture_publication_entry_remove(publication, at);
            if (old.use && !--old.use->publication_refs) texture_publication_use_remove(publication, old.use);
            if (old.native) vk_native_image_release(old.native);
            ++removed;
        }
    }
    unlock();
    if (removed) {
        vk_texture_publication_commit_updates(publication);
        lock();
        content_collect(64);
        unlock();
    }
    return removed;
}

void vk_texture_publication_release(TextureImagePublication *publication) {
    if (!publication) return;
    RWT_REGION_CALL(RWT_REGION_PUBLICATION_LOCK, lock());
    RWT_REGION_CALL(RWT_REGION_PUBLICATION_CANCEL, texture_use_nodes_cancel(publication->head));
    texture_publication_native_updates(publication);
    for (uint32_t i = 0; i < publication->entry_capacity; i++)
        if (publication->entries[i].native) vk_native_image_release(publication->entries[i].native);
    free(publication->entries);
    direct_native_packet_release(publication);
    free(publication); texture_uses.publications--;
    RWT_REGION_CALL(RWT_REGION_PUBLICATION_COLLECT, content_collect(64));
    unlock();
}

TextureUseBatch *vk_texture_uses_seal(uint64_t fence, uint64_t upload_submitted) {
    lock();
    TextureUseBatch *batch = texture_use_active(fence, 0);
    if (batch) {
        texture_use_active_remove(batch);
        // Every upload needed by this closed recording must actually precede its scene queue hand-over.
        for (TextureUseNode *p = batch->head; p; p = p->next)
            if (p->use.instance->upload_sequence > upload_submitted)
                rt_fatal("vk: scene material upload was not submitted before its consumer");
        for (const TextureSamplerUse *set = batch->samplers; set; set = set->next) {
            const TextureImagePublication *manifest = set->sealed_images;
            if (manifest && (manifest->upload_max_dirty || manifest->required_upload > upload_submitted))
                rt_fatal("vk: pooled material upload was not submitted before its consumer");
        }
        texture_uses.sealed_material_nodes += batch->material_nodes;
        if (texture_uses.sealed_material_nodes > texture_uses.peak_sealed_material)
            texture_uses.peak_sealed_material = texture_uses.sealed_material_nodes;
        batch->upload_submitted = upload_submitted;
        __atomic_store_n(&batch->handover, TEXTURE_BATCH_SEALED, __ATOMIC_RELEASE);
        if (batch->effect_part)
            __atomic_store_n(&batch->effect_part->handover, TEXTURE_BATCH_SEALED, __ATOMIC_RELEASE);
            if (vk_gpu_output_observer_on() || vk_present_observe_initialized()) gpu_output_batch_transition(batch->id, GPU_OUTPUT_BATCH_SEALED);
        if (texture_uses.sealed_tail) texture_uses.sealed_tail->next = batch;
        else texture_uses.sealed_head = batch;
        texture_uses.sealed_tail = batch;
    }
    unlock();
    return batch;
}
// These two functions are the only calls allowed while the queue lock is held. No allocation, texture lock or
// Vulkan call occurs here. The queue drops its pointer before completion can reclaim the batch.
void vk_texture_uses_handed(TextureUseBatch *batch, uint64_t queue_point) {
    if (!batch) return;
    if (!queue_point) abort();
    batch->queue_point = queue_point;
    if (__atomic_load_n(&batch->handover, __ATOMIC_RELAXED) != TEXTURE_BATCH_SEALED) abort();
    if (batch->effect_part) {
        batch->effect_part->graphics = (RcRegistryGraphicsStamp){vk_sync_graphics_queue_epoch(), queue_point, batch->id};
        __atomic_store_n(&batch->effect_part->handover, TEXTURE_BATCH_HANDED, __ATOMIC_RELEASE);
    }
    if (vk_gpu_output_observer_on() || vk_present_observe_initialized()) gpu_output_batch_transition(batch->id, GPU_OUTPUT_BATCH_HANDED);
    __atomic_store_n(&batch->handover, TEXTURE_BATCH_HANDED, __ATOMIC_RELEASE);
}
static void effect_part_abandon(TextureUseBatch *batch) {
    if (batch->effect_part)
        __atomic_store_n(&batch->effect_part->handover, TEXTURE_BATCH_ABANDONED, __ATOMIC_RELEASE);
}

void vk_texture_uses_abandon(TextureUseBatch *batch) {
    if (!batch) return;
    if (__atomic_load_n(&batch->handover, __ATOMIC_RELAXED) != TEXTURE_BATCH_SEALED) abort();
    effect_part_abandon(batch);
    if (vk_gpu_output_observer_on() || vk_present_observe_initialized()) gpu_output_batch_transition(batch->id, GPU_OUTPUT_BATCH_ABANDONED);
    __atomic_store_n(&batch->handover, TEXTURE_BATCH_ABANDONED, __ATOMIC_RELEASE);
}
void vk_texture_uses_cancel(uint64_t fence) {
    lock();
    TextureUseBatch *batch = texture_use_active(fence, 0);
    if (batch) {
        texture_use_active_remove(batch);
        if (vk_gpu_output_observer_on() || vk_present_observe_initialized()) gpu_output_batch_transition(batch->id, GPU_OUTPUT_BATCH_ABANDONED);
        effect_part_abandon(batch);
        texture_use_nodes_cancel(batch->head);
        texture_native_uses_release(batch); free(batch); texture_uses.batches--;
    }
    unlock();
}
static void texture_use_batch_settle(TextureUseBatch *batch, uint32_t state) {
    if (state == TEXTURE_BATCH_ABANDONED) texture_use_nodes_cancel(batch->head);
    else {
        // This proof belongs to this exact handed part. It must not advance the guest scene fence or run its
        // deferred writeback, report, event or visibility callbacks.
        if (batch->effect_part) __atomic_store_n(&batch->effect_part->completed, 1, __ATOMIC_RELEASE);
        RcLifetimeCompletion done = {0};
        texture_material_require(rc_lifetime_completion_add(&done, TEXTURE_MATERIAL_GRAPHICS_DOMAIN, batch->queue_point));
        for (TextureUseNode *p = batch->head; p;) {
            TextureUseNode *next = p->next;
            texture_use_unlink(p);
            texture_material_require(texture_material_use_submit(&p->use, batch->upload_submitted, &done));
            texture_material_require(texture_material_use_complete(&p->use, texture_uses.upload_completed, &done));
            free(p);
            texture_uses.nodes--;
            p = next;
        }
    }
    texture_uses.sealed_material_nodes -= batch->material_nodes;
    texture_native_uses_release(batch);
    free(batch);
    texture_uses.batches--;
}

static void texture_use_completed_locked(void) {
    while (texture_uses.sealed_head) {
        TextureUseBatch *batch = texture_uses.sealed_head;
        const uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
        if (state != TEXTURE_BATCH_ABANDONED &&
            (state != TEXTURE_BATCH_HANDED || batch->fence > texture_uses.completed)) break;
        texture_uses.sealed_head = batch->next;
        texture_use_batch_settle(batch, state);
    }
    if (!texture_uses.sealed_head) texture_uses.sealed_tail = NULL;
}
void vk_texture_uses_complete(uint64_t fence, uint64_t upload_completed) {
    lock();
    if (fence > texture_uses.completed) texture_uses.completed = fence;
    if (upload_completed > texture_uses.upload_completed) texture_uses.upload_completed = upload_completed;
    texture_use_completed_locked();
    content_collect(64);
    unlock();
}
void vk_texture_uses_prefix_complete(uint64_t queue_point, uint64_t upload_completed) {
    if (!queue_point) return;
    lock();
    if (upload_completed > texture_uses.upload_completed) texture_uses.upload_completed = upload_completed;
    const uint32_t open = texture_uses.open_material_nodes;
    const uint32_t sealed = texture_uses.sealed_material_nodes;
    const uint32_t publications = texture_uses.nodes - open - sealed - texture_uses.present_material_nodes;
    const uint32_t native = texture_uses.native_nodes, output = texture_uses.output_nodes;
    if (publications > texture_uses.peak_publication_material) texture_uses.peak_publication_material = publications;
    TextureUseBatch **link = &texture_uses.sealed_head, *last = NULL;
    uint32_t parts = 0;
    while (*link) {
        TextureUseBatch *batch = *link;
        const uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
        if (state != TEXTURE_BATCH_HANDED || !batch->queue_point || batch->queue_point > queue_point) {
            last = batch;
            link = &batch->next;
            continue;
        }
        *link = batch->next;
        texture_use_batch_settle(batch, state);
        parts++;
    }
    texture_uses.sealed_tail = last;
    const uint64_t prefix = ++texture_uses.prefixes;
    const uint32_t retired = sealed - texture_uses.sealed_material_nodes;
    texture_uses.retired_parts += parts;
    texture_uses.retired_material_nodes += retired;
    if ((prefix <= 8 || !(prefix % 64)) && texture_uses.prefix_reports < 192) {
        const char *trace = cfg_get("NX2NAVI_RECORDING_PART_TRACE");
        if (trace && *trace == '1') {
            texture_uses.prefix_reports++;
            rt_log("resource-core recording-part retired prefix=%llu queue_point=%llu upload_completed=%llu "
                   "parts=%u parts_total=%llu material=%u material_total=%llu native=%u output=%u "
                   "open_material=%u sealed_material=%u publication_material=%u present_material=%u remaining_sealed_material=%u "
                   "peak_single=%u peak_open=%u peak_sealed=%u peak_publication=%u peak_batches=%u peak_native=%u peak_output=%u",
                   (unsigned long long)prefix, (unsigned long long)queue_point, (unsigned long long)upload_completed,
                   parts, (unsigned long long)texture_uses.retired_parts, retired,
                   (unsigned long long)texture_uses.retired_material_nodes, native - texture_uses.native_nodes,
                   output - texture_uses.output_nodes, open, sealed, publications, texture_uses.present_material_nodes, texture_uses.sealed_material_nodes,
                   texture_uses.peak_single_part, texture_uses.peak_open_material, texture_uses.peak_sealed_material,
                   texture_uses.peak_publication_material, texture_uses.peak_batches, texture_uses.peak_native,
                   texture_uses.peak_output);
        }
    }
    content_collect(64);
    unlock();
}

void vk_texture_effect_parts_idle(uint64_t last_handed) {
    lock();
    // The recorder stopped and the real graphics queue drained. Mark only the exact still-owned handed parts.
    // A pending tail or a later recording that reuses a scene value cannot inherit this receipt.
    for (TextureUseBatch *batch = texture_uses.sealed_head; batch; batch = batch->next)
        if (batch->fence <= last_handed && batch->effect_part &&
            __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE) == TEXTURE_BATCH_HANDED)
            __atomic_store_n(&batch->effect_part->completed, 1, __ATOMIC_RELEASE);
    unlock();
}

void vk_texture_uses_idle(uint64_t last_handed, uint64_t upload_completed) {
    lock();
    uint64_t completed = texture_uses.completed;
    if (last_handed > texture_uses.completed) texture_uses.completed = last_handed;
    if (upload_completed > texture_uses.upload_completed) texture_uses.upload_completed = upload_completed;
    texture_use_completed_locked();
    // The proof covers these handed batches, not a future scene reusing an unsignaled timeline value after restart.
    texture_uses.completed = completed;
    content_collect(64);
    unlock();
}
void vk_texture_uses_cancel_unsubmitted(uint64_t last_handed) {
    lock();
    for (unsigned i = 0; i < TEXTURE_USE_BUCKETS; ++i) {
        TextureUseBatch **link = &texture_uses.active[i];
        while (*link) {
            TextureUseBatch *batch = *link;
            if (batch->fence <= last_handed) { link = &batch->active_next; continue; }
            *link = batch->active_next;
            texture_uses.open_material_nodes -= batch->material_nodes;
            if (vk_gpu_output_observer_on() || vk_present_observe_initialized()) gpu_output_batch_transition(batch->id, GPU_OUTPUT_BATCH_ABANDONED);
            effect_part_abandon(batch);
            texture_use_nodes_cancel(batch->head);
            texture_native_uses_release(batch); free(batch); texture_uses.batches--;
        }
    }
    // The queue has already detached its abandoned pointers. Earlier handed work may still be in flight, so
    // remove only canceled batches rather than advancing the normal completion frontier across that work.
    TextureUseBatch **link = &texture_uses.sealed_head, *tail = NULL;
    while (*link) {
        TextureUseBatch *batch = *link;
        if (__atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE) != TEXTURE_BATCH_ABANDONED) {
            tail = batch; link = &batch->next; continue;
        }
        *link = batch->next;
        texture_use_batch_settle(batch, TEXTURE_BATCH_ABANDONED);
    }
    texture_uses.sealed_tail = tail;
    content_collect(64);
    unlock();
}
// Healthy shutdown calls this after all issued scene work and uploads completed and replay stopped. Unsealed CPU
// recording is canceled explicitly. Publications belong to their descriptor sets and are released by that owner.
void vk_texture_uses_shutdown(void) {
    vk_native_plane_watch_finish();
    lock();
    texture_use_completed_locked();
    if (texture_uses.sealed_head) rt_fatal("vk: material scene uses remain pending at healthy shutdown");
    for (unsigned i = 0; i < TEXTURE_USE_BUCKETS; ++i) {
        TextureUseBatch *batch = texture_uses.active[i];
        while (batch) {
            TextureUseBatch *next = batch->active_next;
            texture_uses.open_material_nodes -= batch->material_nodes;
            effect_part_abandon(batch);
            texture_use_nodes_cancel(batch->head);
            texture_native_uses_release(batch); free(batch); texture_uses.batches--; batch = next;
        }
        texture_uses.active[i] = NULL;
    }
    content_collect(UINT64_MAX);
    unlock();
}
