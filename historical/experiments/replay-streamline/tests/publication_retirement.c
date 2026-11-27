#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef uintptr_t VkImage;
typedef struct VkNativeImageHold {
    VkImage image;
    unsigned table_selected, table_disused, retired, uses;
    struct VkNativeImageHold *next;
} VkNativeImageHold;
typedef struct TextureMaterialInstance TextureMaterialInstance;
typedef struct {
    TextureMaterialInstance *pending_head, *pending_scan_next;
    uint64_t pending_instances, retirement_serial;
} TextureMaterialLedger;
typedef struct { TextureMaterialLedger *ledger; } TextureMaterial;
struct TextureMaterialInstance {
    TextureMaterial *material;
    TextureMaterialInstance *prev, *next;
    unsigned queued;
};
typedef struct TextureUseNode {
    struct { TextureMaterialInstance *instance; } use;
    struct TextureUseNode *next;
} TextureUseNode;
typedef struct {
    VkNativeImageHold *native;
} TexturePublicationEntry;
typedef struct {
    TextureUseNode *head;
    uint64_t negative_native_retirement, negative_material_retirement;
    uint32_t entry_capacity;
    TexturePublicationEntry *entries;
} TextureImagePublication;

static int cmd_lock, texture_lock, requests, comparand_race;
static VkNativeImageHold *race;
static VkNativeImageHold *owner[4];
static uint64_t native_retirement_serial = 1, inspect_count;
static TextureMaterialLedger material_ledger;
static int route_cadence_on;
static struct { uint64_t frames; } gfx_counters;
static VkNativeImageHold **native_image_link(VkImage image) { assert(image < 4); return &owner[image]; }
static void native_image_lock(void) { assert(!cmd_lock); cmd_lock = 1; }
static void plat_rmutex_unlock(int *lock) { assert(lock == &cmd_lock && cmd_lock); cmd_lock = 0; }
static void lock(void) { assert(!texture_lock); texture_lock = 1; }
static void unlock(void) { assert(texture_lock); texture_lock = 0; }
static void vk_exec_texture_publications_request_reclaim(void) { ++requests; }
static void rt_log(const char *format, ...) { (void)format; }

#include "retirement_impl.h"

static int inspect_hold(const VkNativeImageHold *hold) {
    ++inspect_count;
    const int found = vk_native_image_hold_retired(hold);
    if (comparand_race && hold == race) {
        comparand_race = 0;
        vk_native_image_table_disuse(race->image, 1);
    }
    return found;
}

static void both(TextureImagePublication *pub, int result) {
    assert(vk_texture_publication_has_retired(pub) == result);
    assert(original_has_retired(pub) == result);
}

enum { SLOTS = 4096, REPEATS = 100 };
static TexturePublicationEntry entries[SLOTS];

int main(void) {
    VkNativeImageHold a = {.image = 1, .table_selected = 1, .uses = 1};
    VkNativeImageHold b = {.image = 2, .table_selected = 1, .uses = 1};
    owner[1] = &a;
    owner[2] = &b;
    entries[SLOTS - 1].native = &a;
    TextureImagePublication publication = {.entry_capacity = SLOTS, .entries = entries};
    both(&publication, 0);
    assert(publication.negative_native_retirement == vk_native_image_retirement_serial());

    inspect_count = 0;
    for (int i = 0; i < REPEATS; ++i) assert(!original_has_retired(&publication));
    const uint64_t old_slots = inspect_count;
    inspect_count = 0;
    for (int i = 0; i < REPEATS; ++i) assert(!vk_texture_publication_has_retired(&publication));
    assert(old_slots == REPEATS * SLOTS && inspect_count == 0);

    vk_native_image_table_disuse(a.image, 1);
    assert(requests == 1);
    both(&publication, 1);
    vk_native_image_table_disuse(a.image, 0);
    both(&publication, 0);
    vk_native_image_table_disuse(a.image, 1);
    vk_native_image_table_disuse(a.image, 0);
    both(&publication, 0);

    // An already retired holder can enter an updated manifest without a new producer notification.
    vk_native_image_table_disuse(b.image, 1);
    both(&publication, 0);
    entries[1024].native = &b;
    publication.negative_native_retirement = 0;
    both(&publication, 1);
    entries[1024].native = NULL;
    both(&publication, 0);

    native_image_lock();
    assert(native_image_detach(a.image) == &a);
    plat_rmutex_unlock(&cmd_lock);
    VkNativeImageHold reused = {.image = 1, .table_selected = 1, .uses = 1};
    owner[1] = &reused;
    both(&publication, 1);
    entries[SLOTS - 1].native = &reused;
    publication.negative_native_retirement = 0;
    both(&publication, 0);

    TextureMaterial material = {.ledger = &material_ledger};
    TextureMaterialInstance i = {.material = &material};
    TextureUseNode use = {.use = {&i}};
    publication.head = &use;
    publication.negative_native_retirement = 0;
    both(&publication, 0);
    texture_material_pending_insert(&i);
    both(&publication, 1);
    publication.head = NULL;
    both(&publication, 0);

    publication.negative_native_retirement = 0;
    race = &reused;
    comparand_race = 1;
    assert(!vk_texture_publication_has_retired(&publication));
    assert(!publication.negative_native_retirement);
    both(&publication, 1);
    vk_native_image_table_disuse(reused.image, 0);
    both(&publication, 0);

    native_retirement_serial = UINT64_MAX - 1;
    vk_native_image_table_disuse(reused.image, 1);
    assert(!vk_native_image_retirement_serial());
    both(&publication, 1);
    vk_native_image_table_disuse(reused.image, 0);
    both(&publication, 0);
    native_retirement_serial = 1;
    material_ledger.retirement_serial = UINT64_MAX;
    both(&publication, 0);
    inspect_count = 0;
    assert(!vk_texture_publication_has_retired(&publication) && inspect_count == 1);

    printf("Equivalent retire results for native detach/reuse, disuse cancel, material queue, membership and racing retirement. "
           "%llu existing native-slot checks to zero cache-hit checks (%d reuses).\n", (unsigned long long)old_slots, REPEATS);
}
