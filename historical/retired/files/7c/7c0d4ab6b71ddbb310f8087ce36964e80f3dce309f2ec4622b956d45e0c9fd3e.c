#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint64_t VkImage;
typedef void *VmaAllocation;
typedef struct { uint32_t value; } ImgKey;
#include "vk_texture_material.h"
#include "nvn_hmap.h"
enum { DISTINCT = 5500, PREFIXES = 120, BANKS = 4, DIRECT = 36 };
typedef struct { uint64_t generation; } VkNativeImageFact;
typedef struct VkNativeImageHold { VkNativeImageFact fact; uint32_t refs; } VkNativeImageHold;
typedef struct VkTextureTableViewHold VkTextureTableViewHold;
void vk_texture_table_view_hold_retain(VkTextureTableViewHold *held);
static VkNativeImageHold natives[DISTINCT + 1];
static VkNativeImageHold *vk_native_image_hold_selected(VkImage image) {
    if (!image || image > DISTINCT) return NULL;
    VkNativeImageHold *hold = &natives[image];
    assert(hold->fact.generation);
    hold->refs++;
    return hold;
}
static int vk_native_image_fact(VkNativeImageHold *hold, VkNativeImageFact *out, void *writer) {
    (void)writer;
    if (!hold || !hold->refs) return 0;
    *out = hold->fact;
    return 1;
}
static void vk_native_image_retain(VkNativeImageHold *hold) { if (hold) { assert(hold->refs); hold->refs++; } }
static void vk_native_image_release(VkNativeImageHold *hold) { if (hold) { assert(hold->refs); hold->refs--; } }
static int vk_native_image_hold_retired(VkNativeImageHold *hold) { (void)hold; return 0; }
static unsigned lock_depth;
static void lock(void) { lock_depth++; }
static void unlock(void) { assert(lock_depth); lock_depth--; }
static void rt_fatal(const char *fmt, ...) { fputs(fmt, stderr); abort(); }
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

typedef struct TexturePublicationNative {
    VkNativeImageHold *hold;
    struct TexturePublicationNative *next;
} TexturePublicationNative;

struct TextureImagePublication {
    TextureUseNode *head, *buckets[TEXTURE_USE_BUCKETS];
    uint64_t last_batch;
    struct TexturePublicationEntry *entries;
    TextureUseNode *pending;
    TexturePublicationNative *pending_native;
    uint32_t entry_limit, entry_count, entry_capacity;
};
typedef struct TexturePublicationEntry {
    uint32_t index;
    TextureUseNode *use;
    VkImage image;
    VkNativeImageHold *native;
} TexturePublicationEntry;

static struct { TextureMaterialInstance *images[TEXTURE_IMAGE_BUCKETS]; uint32_t nodes; } texture_uses;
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
    if (texture_uses.nodes == TEXTURE_USE_LIMIT) rt_fatal("vk: recorded material-use capacity exhausted");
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
static void texture_use_unlink(TextureUseNode *node) {
    TextureMaterialInstance *instance = node->use.instance;
    if (node->instance_prev) node->instance_prev->instance_next = node->instance_next;
    else instance->use_head = node->instance_next;
    if (node->instance_next) node->instance_next->instance_prev = node->instance_prev;
}
static void texture_publication_use_remove(TextureImagePublication *publication, TextureUseNode *node) {
    if (node->publication_refs) rt_fatal("vk: removing a referenced material publication");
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
// A selected view can outlive the material's current association before a descriptor set adopts it.
// Share one retained material use per physical image generation while any desired or suspended view exists.


struct VkTextureTableViewHold {
    uint64_t key[3];
    VkNativeImageHold *native;
    TextureUseNode *material;
    uint32_t refs;
};

static nvn_hmap texture_table_view_holds;
static TextureImagePublication texture_table_view_materials;

VkTextureTableViewHold *vk_texture_table_view_hold_locked(VkImage image) {
    VkNativeImageHold *native = vk_native_image_hold_selected(image);
    VkNativeImageFact fact;
    if (!native || !vk_native_image_fact(native, &fact, NULL)) {
        vk_native_image_release(native);
        return NULL;
    }
    TextureMaterialInstance *material = content_use_image_find(image);
    const uint64_t key[] = {(uintptr_t)native, fact.generation, material ? material->value.id : 0};
    if (!texture_table_view_holds.klen) nvn_hm_init(&texture_table_view_holds, sizeof key);
    VkTextureTableViewHold *held = nvn_hm_get(&texture_table_view_holds, key);
    if (held) {
        vk_texture_table_view_hold_retain(held);
        vk_native_image_release(native);
        return held;
    }
    held = calloc(1, sizeof *held);
    if (!held) {
        vk_native_image_release(native);
        return NULL;
    }
    memcpy(held->key, key, sizeof held->key);
    held->native = native;
    held->refs = 1;
    if (material) {
        held->material = texture_use_insert(&texture_table_view_materials.head, texture_table_view_materials.buckets,
                                            material, NULL);
        held->material->publication_refs++;
    }
    nvn_hm_put(&texture_table_view_holds, held->key, held);
    return held;
}

void vk_texture_table_view_hold_retain(VkTextureTableViewHold *held) {
    if (held && __atomic_add_fetch(&held->refs, 1, __ATOMIC_RELAXED) < 2)
        rt_fatal("vk: invalid texture table view retain");
}

void vk_texture_table_view_hold_release(VkTextureTableViewHold *held) {
    if (!held) return;
    lock();
    if (!__atomic_sub_fetch(&held->refs, 1, __ATOMIC_ACQ_REL)) {
        nvn_hm_del(&texture_table_view_holds, held->key);
        if (held->material && !--held->material->publication_refs)
            texture_publication_use_remove(&texture_table_view_materials, held->material);
        vk_native_image_release(held->native);
        free(held);
    }
    unlock();
}

VkNativeImageHold *vk_texture_table_view_hold_native(VkTextureTableViewHold *held) {
    VkNativeImageHold *native = held ? held->native : NULL;
    vk_native_image_retain(native);
    return native;
}

int vk_texture_table_view_retired_locked(VkTextureTableViewHold *held) {
    return held && (vk_native_image_hold_retired(held->native) ||
                    (held->material && held->material->use.instance->queued));
}

static TextureMaterialLedger ledger;
static TextureMaterial materials[DISTINCT];
static VkTextureTableViewHold *desired[DISTINCT];
static TextureImagePublication banks[BANKS];

int main(void) {
    for (unsigned i = 0; i < DISTINCT; ++i) {
        VkImage image = i + 1;
        natives[image].fact.generation = image;
        assert(texture_material_init(&materials[i], &ledger, image, (void *)(uintptr_t)image,
                                      &(ImgKey){i}, 4096, 1));
        materials[i].ready = 1;
        content_use_image_add(materials[i].resident.instance);
        desired[i] = vk_texture_table_view_hold_locked(image);
        assert(desired[i] && texture_uses.nodes == i + 1);
    }
    assert(!vk_texture_table_view_hold_locked(0));
    for (unsigned bank = 0; bank < BANKS; ++bank)
        for (unsigned i = 0; i < DISTINCT; ++i)
            texture_use_insert(&banks[bank].head, banks[bank].buckets, materials[i].resident.instance, NULL);

    // Retain an already selected physical version across affinity change and material eviction. An
    // admitted future publication must fork the detached instance, even after the old bank settles.
    TextureMaterialResidency old = texture_material_take_residency(&materials[0]);
    assert(old.image == 1 && old.instance->queued && vk_texture_table_view_retired_locked(desired[0]));
    unsigned high = texture_uses.nodes;
    for (unsigned prefix = 0; prefix < PREFIXES; ++prefix) {
        for (unsigned i = 0; i < DISTINCT; ++i) {
            VkTextureTableViewHold *another_kind = vk_texture_table_view_hold_locked(i + 1);
            assert(another_kind == desired[i]);
            vk_texture_table_view_hold_release(another_kind);
        }
        TextureImagePublication direct = {0};
        for (unsigned i = 0; i < DIRECT; ++i) {
            TextureMaterialInstance *instance = i ? materials[i].resident.instance : old.instance;
            assert(texture_use_insert(&direct.head, direct.buckets, instance, NULL)->use.instance == instance);
        }
        if (high < texture_uses.nodes) high = texture_uses.nodes;
        while (direct.head) texture_publication_use_remove(&direct, direct.head);
        assert(texture_uses.nodes == (BANKS + 1) * DISTINCT);
    }
    assert((uint64_t)DISTINCT * PREFIXES > TEXTURE_USE_LIMIT);
    assert(high == (BANKS + 1) * DISTINCT + DIRECT);
    for (unsigned bank = 0; bank < BANKS; ++bank)
        while (banks[bank].head) texture_publication_use_remove(&banks[bank], banks[bank].head);
    assert(!texture_material_instance_defer_ready(old.instance));
    for (unsigned i = 0; i < DISTINCT; ++i) {
        vk_texture_table_view_hold_release(desired[i]);
        assert(!natives[i + 1].refs);
    }
    assert(texture_material_instance_defer_ready(old.instance));
    assert(!texture_uses.nodes && !texture_table_view_holds.n && !lock_depth);
    printf("real table holders: %u distinct, %u exact prefixes, high %u material nodes, old duplicate count %llu\n",
           DISTINCT, PREFIXES, high, (unsigned long long)DISTINCT * PREFIXES);
}
