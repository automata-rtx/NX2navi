#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RWT_REGION(...) ((void)0)
#define RWT_REGION_CALL(region, call) call
#define rt_fatal(message) abort()

typedef uintptr_t VkImage;
typedef struct TextureMaterialInstance TextureMaterialInstance;
typedef struct { TextureMaterialInstance *instance; } TextureMaterialUse;
typedef struct TextureUseNode {
    struct TextureUseNode *next;
    TextureMaterialUse use;
} TextureUseNode;
struct TextureMaterialInstance { TextureUseNode node; unsigned mask; };
typedef struct { unsigned id, members; } TextureUseBatch;
typedef struct {
    TextureUseNode *head, *buckets[1];
    unsigned entry_limit, direct_native, last_batch;
} TextureImagePublication;
typedef void VkSamplerSetLease;
static TextureMaterialInstance material[2];
static TextureUseBatch active;
static unsigned recording, lookup_count, capture_count, image_lookup_count, native_count;
static void lock(void) {}
static void unlock(void) {}
static unsigned vk_exec_recording_fence(void) { return recording; }
static TextureUseBatch *texture_use_active(unsigned fence, int create) {
    lookup_count++;
    return fence && (create || active.members) ? &active : NULL;
}
static TextureMaterialInstance *content_use_image_find(VkImage image) {
    image_lookup_count++;
    return image && image <= 2 ? &material[image - 1] : NULL;
}
static TextureUseNode *texture_use_find(TextureUseNode *const *buckets, const TextureMaterialInstance *instance) {
    for (TextureUseNode *n = *buckets; n; n = n->next)
        if (n->use.instance == instance) return n;
    return NULL;
}
static TextureUseNode *texture_use_insert(TextureUseNode **head, TextureUseNode **buckets,
    TextureMaterialInstance *instance, const TextureMaterialUse *previous) {
    (void)previous;
    TextureUseNode *node = texture_use_find(buckets, instance);
    if (node) return node;
    node = &instance->node;
    node->next = *head;
    node->use.instance = instance;
    return *buckets = *head = node;
}
static void texture_batch_insert(TextureUseBatch *batch, TextureMaterialInstance *instance, const TextureMaterialUse *provider) {
    assert(provider->instance == instance);
    capture_count++;
    batch->members |= instance->mask;
}
static void direct_native_packet_use(TextureImagePublication *publication, TextureUseBatch *batch) {
    (void)publication;
    (void)batch;
    native_count++;
}
static uint64_t texture_sampler_publication_use_locked(VkSamplerSetLease *lease, TextureImagePublication *images) {
    (void)lease;
    (void)images;
    return 0;
}

#include "publication-under-test.inc"

typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { unsigned lo, hi; } RcSourceRange;
typedef struct { RcSourceRange range; unsigned mapping; } RcInterval;
typedef struct { RcSourceRange range; VkImage image; unsigned observed_roles, slot; } VkNativeEffectExtent;
typedef struct { unsigned items[12], count; int overflow; } VkNativeEffectOrigins;
typedef struct {
    VkNativeEffectOrigins *origins;
    uint64_t topology;
    VkNativeEffectExtent extents[8];
    uint32_t count;
    int unknown;
    uint32_t observed_opcode;
} VkNativeEffectSet;
typedef enum {
    VK_NATIVE_EFFECT_READY, VK_NATIVE_EFFECT_UNSEALED, VK_NATIVE_EFFECT_TOPOLOGY,
    VK_NATIVE_EFFECT_UNKNOWN, VK_NATIVE_EFFECT_CONFLICT, VK_NATIVE_EFFECT_NO_EXACT_WRITER,
} VkNativeEffectResult;
typedef struct {
    RcRegistryPosition writer, blocked;
    VkImage writer_image, affected_image;
    uint64_t writer_batch, block_batch;
    VkNativeEffectResult reason;
    RcSourceRange affected;
    unsigned opcode, roles, slot;
    int actual_same_image, emitted, record_seen;
} VkNativeOutputReason;
enum { VN_OUT_OBS_OPAQUE = 7 };
typedef int PlatMutex;
#define PLAT_MUTEX_INIT 0
#define __ATOMIC_ACQUIRE 0
#define __atomic_load_n(pointer, order) (*(pointer))
static void plat_mutex_lock(PlatMutex *mutex) { (void)mutex; }
static void plat_mutex_unlock(PlatMutex *mutex) { (void)mutex; }
static int rc_registry_position_valid(RcRegistryPosition at) { return at.scene && at.ordinal; }
static int rc_registry_position_compare(RcRegistryPosition a, RcRegistryPosition b) {
    return a.scene != b.scene ? (a.scene > b.scene) - (a.scene < b.scene) :
        (a.ordinal > b.ordinal) - (a.ordinal < b.ordinal);
}
static unsigned overlaps;
static int rc_range_overlap(RcSourceRange a, RcSourceRange b) {
    overlaps++;
    return a.lo < b.hi && b.lo < a.hi;
}

#include "declares-under-test.inc"

static void check_publication(void) {
    TextureImagePublication publication = {0};
    material[0].mask = 1;
    material[1].mask = 2;
    const VkImage one[] = {0, 1, 1, 0, 9};
    const VkImage two[] = {1, 2, 2};

    vk_texture_publication_add_and_use(&publication, one, 5);
    assert(active.members == 0 && capture_count == 0 && publication.head == &material[0].node);
    recording = 43;
    active.id = 5;
    lookup_count = image_lookup_count = 0;
    vk_texture_publication_add_and_use(&publication, one, 5);
    assert(active.members == 1 && publication.last_batch == 5 && native_count == 1);
#if CANDIDATE
    assert(lookup_count == 1 && image_lookup_count == 3 && capture_count == 1);
#else
    assert(lookup_count == 2 && image_lookup_count == 5 && capture_count == 3);
#endif

    capture_count = 0;
    vk_texture_publication_add_and_use(&publication, two, 3);
    assert(active.members == 3 && native_count == 1);
#if CANDIDATE
    assert(capture_count == 1);
#else
    assert(capture_count == 3);
#endif

    active = (TextureUseBatch){.id = 6};
    vk_texture_publication_add_and_use(&publication, NULL, 0);
    assert(active.members == 3 && publication.last_batch == 6 && native_count == 2);
}

static void check_history(void) {
    const RcRegistryPosition writer = {10, 3};
    const RcRegistryPosition first = {10, 5};
    const RcRegistryPosition second = {10, 7};
    NativeOutputWatch *watch = &native_output_watches[0];
    *watch = (NativeOutputWatch){.owner = 23, .writer = writer, .mapped = {{10, 20}, 1}, .topology = 4};
    native_output_watching = 1;
    native_effect_scene = 10;
    native_effect_epoch = 3;

    const VkNativeEffectOrigins origins = {.items = {42}, .count = 1};
    NativeEffectDeclaration *slot = &native_effect_history[1];
    slot->effects.extents[7].image = 987;
    VkNativeEffectSet set = {.origins = (VkNativeEffectOrigins *)&origins, .topology = 4,
        .count = 1, .observed_opcode = 33, .extents = {{{10, 20}, 9, 5, 1}}};
    vk_native_effect_publish(writer, &set);
    assert(slot->ordinal == writer.ordinal && slot->epoch == 3 && slot->effects.origins == NULL &&
        slot->effects.count == 1 && slot->effects.extents[0].image == 9 && slot->origins.items[0] == 42);
#if CANDIDATE
    assert(slot->effects.extents[7].image == 987);
#else
    assert(slot->effects.extents[7].image == 0);
#endif

    vk_native_effect_publish(first, &set);
    assert(watch->blocked.ordinal == first.ordinal && watch->reason == VK_NATIVE_EFFECT_CONFLICT &&
           overlaps == 1 && watch->observed.opcode == 33);
    vk_native_effect_publish(second, &set);
    assert(watch->blocked.ordinal == first.ordinal && overlaps == (CANDIDATE ? 1u : 2u));

    watch->blocked = second;
    set.observed_opcode = 88;
    native_output_observe(watch, first, &set);
    assert(watch->blocked.ordinal == first.ordinal && watch->observed.opcode == 88);
    set.count = 0;
    set.unknown = 1;
    native_output_observe(watch, first, &set);
    assert(watch->reason == VK_NATIVE_EFFECT_CONFLICT && watch->observed.opcode == 88);
}

int main(void) {
    check_publication();
    check_history();
    printf("%s publication and declaration checks passed\n", CANDIDATE ? "candidate" : "baseline");
    return 0;
}
