#include <assert.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t VkImage;
typedef struct { uint64_t generation; } VkNativeImageFact;
typedef struct { VkNativeImageFact fact; unsigned uses, table_selected; } VkNativeImageHold;
typedef struct VkTextureTableViewHold VkTextureTableViewHold;
typedef struct { struct { uint64_t id; } value; } TextureMaterialInstance;
typedef struct { unsigned publication_refs; } TextureUseNode;
typedef struct { TextureUseNode *head, *buckets[1]; } TextureImagePublication;
typedef struct { const uint64_t *key[8]; void *value[8]; size_t klen, count; } nvn_hmap;

static int cmd_lock, fail_alloc;
static unsigned lock_count;
static VkNativeImageHold records[] = {{{11}, 0, 0}, {{22}, 0, 0}};
static VkNativeImageHold *selected = &records[0];
static TextureMaterialInstance materials[] = {{{110}}, {{220}}};
static TextureMaterialInstance *current = &materials[0];
static TextureUseNode use[4];
static unsigned use_count;

static void rt_fatal(const char *message) { fputs(message, stderr); abort(); }
static void native_image_lock(void) { assert(!cmd_lock); ++lock_count; cmd_lock = 1; }
static void plat_rmutex_unlock(int *lock) { assert(*lock); *lock = 0; }
static VkNativeImageHold *native_image_register(VkImage image, int required) {
    assert(cmd_lock && !required);
    return image == 99 ? NULL : selected;
}
static int vk_native_image_fact(VkNativeImageHold *hold, VkNativeImageFact *fact, const void *writer) {
    assert(!writer);
    native_image_lock();
    int live = hold && hold->uses;
    if (live) *fact = hold->fact;
    plat_rmutex_unlock(&cmd_lock);
    return live;
}
static void vk_native_image_release(VkNativeImageHold *hold) {
    if (!hold) return;
    native_image_lock();
    assert(hold->uses);
    --hold->uses;
    plat_rmutex_unlock(&cmd_lock);
}
static TextureMaterialInstance *content_use_image_find(VkImage image) { assert(image); return current; }
static TextureUseNode *texture_use_insert(TextureUseNode **head, TextureUseNode **bucket,
        TextureMaterialInstance *material, const void *ignored) {
    (void)head; (void)bucket;
    assert(material && !ignored && use_count < 4);
    return &use[use_count++];
}
static void nvn_hm_init(nvn_hmap *map, size_t klen) { map->klen = klen; }
static void *nvn_hm_get(const nvn_hmap *map, const uint64_t *key) {
    for (unsigned i = 0; i < map->count; ++i)
        if (!memcmp(key, map->key[i], map->klen)) return map->value[i];
    return NULL;
}
static void nvn_hm_put(nvn_hmap *map, const uint64_t *key, void *value) {
    assert(map->count < 8 && !nvn_hm_get(map, key));
    map->key[map->count] = key;
    map->value[map->count++] = value;
}
static void vk_texture_table_view_hold_retain(VkTextureTableViewHold *held);
static void *fixture_calloc(size_t n, size_t bytes) {
    return fail_alloc ? NULL : calloc(n, bytes);
}

#define calloc fixture_calloc
#include "native_generation_under_test.inc"
#undef calloc

static void vk_texture_table_view_hold_retain(VkTextureTableViewHold *held) { assert(held->refs); ++held->refs; }

int main(int argc, char **argv) {
    assert(argc == 2);
    VkTextureTableViewHold *(*get)(VkImage) = atoi(argv[1]) ?
        vk_texture_table_view_hold_locked : legacy_view_hold_locked;
    uint64_t generation = 77;
    assert(!vk_native_image_hold_selected_generation(0, &generation) && generation == 0);
    assert(!get(0) && !get(99));
    VkTextureTableViewHold *a = get(1), *again = get(1);
    assert(a && again == a && a->refs == 2 && a->native == &records[0] && records[0].uses == 1);
    current = &materials[1];
    VkTextureTableViewHold *b = get(1);
    assert(b && b != a && b->material != a->material && records[0].uses == 2);
    // A distinct current native owner with the same raw image value needs its own key.
    selected = &records[1];
    VkTextureTableViewHold *c = get(1);
    assert(c && c != b && c->native != b->native && records[1].uses == 1);
    fail_alloc = 1;
    current = NULL;
    assert(!get(1) && records[1].uses == 1);
    assert(records[0].table_selected && records[1].table_selected && !cmd_lock);
    unsigned signature = (unsigned)(a->key[1] + a->key[2] + b->key[1] + b->key[2] + c->key[1] + c->key[2]);
    for (unsigned i = 0; i < texture_table_view_holds.count; ++i)
        free(texture_table_view_holds.value[i]);
    printf("{\"signature\":%u,\"lock_acquisitions\":%u}\n", signature, lock_count);
    return 0;
}
