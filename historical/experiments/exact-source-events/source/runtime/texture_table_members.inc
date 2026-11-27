#include "vk_texture_table.h"
#include "texture_pool_registration.h"
#include "texture_table_source_keys.h"

enum { IMAGE_TABLE_MEMBERSHIP_WORDS = (VK_POOL_TEX + 63) / 64 };
enum { IMAGE_TABLE_SOURCE_HISTORY = 65536 };

static uint64_t texture_table_source_serial = 1;
static uint64_t texture_table_source_history[IMAGE_TABLE_SOURCE_HISTORY];
static uint64_t *texture_table_source_keys;
static TableAddressEvent texture_table_address_events[IMAGE_TABLE_SOURCE_HISTORY];
static TableAddressCensus texture_table_address_census;
static uint64_t texture_table_address_first;

static uint64_t table_address_annotate_locked(uint64_t address, unsigned kind, uint64_t release) {
    const uint64_t serial = texture_table_source_serial;
    if (serial == UINT64_MAX) return 0;
    TableAddressEvent *event = &texture_table_address_events[serial % IMAGE_TABLE_SOURCE_HISTORY];
    if (event->address != address || event->kind != TABLE_ADDRESS_OTHER) return 0;
    event->kind = kind;
    event->release = release;
    return serial;
}

static void table_address_census_report_locked(void) {
    static uint64_t window;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame / 60 == window) return;
    window = frame / 60;
    const TableAddressCensus *s = &texture_table_address_census;
    rt_log("resource-core address grouping frame=%llu windows=%llu large_windows=%llu releases=%llu "
           "takebacks=%llu adjacent=%llu replaced=%llu same=%llu candidate_visits=%llu visited=%llu "
           "full_proofs=%llu shared_proofs=%llu shared_serials=%llu",
           (unsigned long long)frame, (unsigned long long)s->windows, (unsigned long long)s->large_windows,
           (unsigned long long)s->releases, (unsigned long long)s->takebacks, (unsigned long long)s->adjacent,
           (unsigned long long)s->replaced, (unsigned long long)s->same,
           (unsigned long long)s->candidate_visits, (unsigned long long)s->visited,
           (unsigned long long)s->full_proofs, (unsigned long long)s->shared_proofs,
           (unsigned long long)s->shared_serials);
}

static void texture_table_source_publish_locked(uint64_t address, uint64_t key) {
    if (texture_table_source_serial == UINT64_MAX) return;
    uint64_t next = ++texture_table_source_serial;
    const uint64_t slot = next % IMAGE_TABLE_SOURCE_HISTORY;
    texture_table_source_history[slot] = address;
    if (texture_table_source_keys) texture_table_source_keys[slot] = key;
    if (route_cadence_on) {
        if (!texture_table_address_first) texture_table_address_first = next;
        texture_table_address_events[slot] = (TableAddressEvent){.address = address};
    }
}

static void texture_table_source_changed_locked(uint64_t address) {
    texture_table_source_publish_locked(address, 0);
}

static void texture_table_source_flip_locked(const Tex *entry, int broad) {
    // A native availability flip changes this address's exact map key. Host-backed,
    // overwritten and superseded cases may perform collateral source changes.
    const uint64_t key = texture_table_source_keys && !broad && !entry->superseded && !entry->overwritten &&
        !entry->material && !from_storage(entry) && nvn_gpu_only(entry->key.addr) ? key_hash(&entry->key) : 0;
    texture_table_source_publish_locked(entry->key.addr, key);
}

int vk_texture_table_source_keys_enable_locked(void) {
    if (!texture_table_source_keys)
        texture_table_source_keys = calloc(IMAGE_TABLE_SOURCE_HISTORY, sizeof *texture_table_source_keys);
    return texture_table_source_keys != NULL;
}

uint64_t vk_texture_table_source_serial_locked(void) { return texture_table_source_serial; }

static void texture_table_source_census_locked(uint64_t start, uint64_t end) {
    if (!route_cadence_on) return;
    table_address_census_report_locked();
    if (texture_table_address_first && start >= texture_table_address_first - 1)
        table_address_census_drain(&texture_table_address_census, texture_table_address_events,
                                   IMAGE_TABLE_SOURCE_HISTORY, start, end);
}

int vk_texture_table_source_changes_locked(uint64_t *cursor, void (*visit)(uint64_t, void *), void *context) {
    uint64_t end = texture_table_source_serial;
    if (!*cursor || end == UINT64_MAX || *cursor > end || end - *cursor > IMAGE_TABLE_SOURCE_HISTORY) {
        *cursor = end;
        return 0;
    }
    texture_table_source_census_locked(*cursor, end);
    if (*cursor == end) return 1;
    if (end - *cursor == 1) {
        *cursor = end;
        visit(texture_table_source_history[end % IMAGE_TABLE_SOURCE_HISTORY], context);
        return 1;
    }
    // Each visit resolves the final address state under the texture lock. Preserve the first
    // visit in this read window. A hash collision only causes an extra visit.
    static uint64_t seen[256];
    const uint64_t start = *cursor;
    while (*cursor < end) {
        uint64_t pos = ++*cursor;
        uint64_t address = texture_table_source_history[pos % IMAGE_TABLE_SOURCE_HISTORY];
        uint64_t bucket = ((address ^ (address >> 32)) * UINT64_C(11400714819323198485)) >> 56;
        uint64_t prior = seen[bucket];
        if (prior > start && prior < pos && texture_table_source_history[prior % IMAGE_TABLE_SOURCE_HISTORY] == address)
            continue;
        seen[bucket] = pos;
        visit(address, context);
    }
    return 1;
}

typedef struct {
    TextureTableSourceKeyVisit visit;
    void *context;
} TextureTableBroadSourceVisit;

static void texture_table_source_broad(uint64_t address, void *opaque) {
    TextureTableBroadSourceVisit *broad = opaque;
    broad->visit(address, 0, broad->context);
}

int vk_texture_table_source_changes_keys_locked(uint64_t *cursor, TextureTableSourceKeyVisit visit, void *context) {
    const uint64_t end = texture_table_source_serial;
    enum { KEY_WINDOW = 64 };
    if (!texture_table_source_keys || !*cursor || end == UINT64_MAX || *cursor > end || end - *cursor > KEY_WINDOW) {
        TextureTableBroadSourceVisit broad = {visit, context};
        return vk_texture_table_source_changes_locked(cursor, texture_table_source_broad, &broad);
    }
    texture_table_source_census_locked(*cursor, end);
    if (*cursor == end) return 1;
    if (end - *cursor == 1) {
        const uint64_t slot = ++*cursor % IMAGE_TABLE_SOURCE_HISTORY;
        visit(texture_table_source_history[slot], texture_table_source_keys[slot], context);
        return 1;
    }
    struct { uint64_t address, key; } changes[KEY_WINDOW];
    uint8_t slots[KEY_WINDOW * 2] = {0};
    unsigned count = 0;
    while (*cursor < end) {
        const uint64_t at = ++*cursor % IMAGE_TABLE_SOURCE_HISTORY;
        const uint64_t address = texture_table_source_history[at], key = texture_table_source_keys[at];
        unsigned slot = (unsigned)(((address ^ (address >> 32)) * UINT64_C(11400714819323198485)) >> 57);
        while (slots[slot] && changes[slots[slot] - 1].address != address) slot = (slot + 1) % (KEY_WINDOW * 2);
        if (!slots[slot]) {
            changes[count] = (__typeof__(changes[0])){address, key};
            slots[slot] = (uint8_t)++count;
        } else {
            const unsigned found = (unsigned)slots[slot] - 1;
            changes[found].key = texture_table_source_merge_key(changes[found].key, key);
        }
    }
    for (unsigned i = 0; i < count; ++i) visit(changes[i].address, changes[i].key, context);
    return 1;
}

typedef struct TextureTableMembers {
    struct TextureTableMembers *next;
    NvnTexturePoolIdentity identity;
    VkTextureTableCut *published;
    uint64_t membership[IMAGE_TABLE_MEMBERSHIP_WORDS];
    uint32_t active, references;
    // The registry owns these current registrations. Replace or clear the index under the texture
    // lock before any reader can observe a different authored publication.
    ImageTableRegistration *current[];
} TextureTableMembers;

struct VkTextureTableCut {
    TextureTableMembers *members;
    ImageTableRegistrationCut registrations;
    uint32_t references;
};

static ImageTableRegistrations texture_table_registrations;
static TextureTableMembers *texture_table_members;
static nvn_hmap texture_table_objects;
static void texture_table_object_unlink(ImageTableRegistration *record);

static TextureTableMembers **texture_table_members_slot(uint64_t incarnation) {
    TextureTableMembers **entry = &texture_table_members;
    while (*entry && (*entry)->identity.incarnation != incarnation) entry = &(*entry)->next;
    return entry;
}

static void texture_table_retired_collect(void) {
    if (texture_table_registrations.registry && !texture_table_members)
        image_table_registrations_finish(&texture_table_registrations);
}

static void texture_table_members_release(TextureTableMembers *members) {
    if (!--members->references) free(members);
}

static TextureTableMembers *texture_table_get_locked(NvnTexturePoolIdentity identity) {
    if (!texture_table_registrations.registry &&
            !image_table_registrations_init(&texture_table_registrations, (RcRegistryConfig){2 * VK_POOL_TEX, 1, 4096}))
        return NULL;
    texture_table_registrations.dispose = texture_table_object_unlink;
    TextureTableMembers **slot = texture_table_members_slot(identity.incarnation);
    if (!*slot) {
        uint32_t count = identity.count < VK_POOL_TEX ? identity.count : VK_POOL_TEX;
        *slot = calloc(1, sizeof **slot + count * sizeof (*slot)->current[0]);
        if (!*slot) return NULL;
        (*slot)->identity = identity;
        (*slot)->references = 1;
    }
    return (*slot)->identity.count == identity.count ? *slot : NULL;
}

void vk_texture_table_cut_retain_locked(VkTextureTableCut *cut) {
    if (!cut || cut->references == UINT32_MAX) rt_fatal("vk: texture table cut references exhausted");
    cut->references++;
}

void vk_texture_table_cut_release_locked(VkTextureTableCut *cut) {
    if (!cut || --cut->references) return;
    if (image_table_registration_release(&texture_table_registrations, &cut->registrations) != RC_REGISTRY_OK)
        rt_fatal("vk: texture table lost its authored registration cut");
    texture_table_members_release(cut->members);
    free(cut);
    texture_table_retired_collect();
}

static void texture_table_changed_locked(TextureTableMembers *members) {
    VkTextureTableCut *published = members->published;
    members->published = NULL;
    vk_texture_table_cut_release_locked(published);
}

static void texture_table_object_link(ImageTableRegistration *record) {
    const uint64_t serial = record->descriptor.serial;
    if (!texture_table_objects.klen) nvn_hm_init(&texture_table_objects, sizeof serial);
    record->object_previous = NULL;
    record->object_next = nvn_hm_get(&texture_table_objects, &serial);
    if (record->object_next) record->object_next->object_previous = record;
    nvn_hm_put(&texture_table_objects, &serial, record);
}

static void texture_table_object_unlink(ImageTableRegistration *record) {
    if (record->object_previous) record->object_previous->object_next = record->object_next;
    else if (record->object_next) nvn_hm_put(&texture_table_objects, &record->descriptor.serial, record->object_next);
    else nvn_hm_del(&texture_table_objects, &record->descriptor.serial);
    if (record->object_next) record->object_next->object_previous = record->object_previous;
    record->object_next = record->object_previous = NULL;
}

static void texture_table_finalize_object_locked(uint64_t serial) {
    if (!texture_table_objects.klen) return;
    for (ImageTableRegistration *r = nvn_hm_get(&texture_table_objects, &serial); r; r = r->object_next) {
        if (r->finalized) continue;
        // A retained authored cut can outlive replacement or the pool itself. A cell that has not
        // selected a provider must still see the texture object's actual finalization at its read.
        TextureTableMembers *members = *texture_table_members_slot(r->pool);
        if (!members || members->current[r->cell] != r) {
            r->finalized = texture_table_registrations.publication;
            continue;
        }
        if (texture_table_registrations.publication == UINT64_MAX)
            rt_fatal("vk: texture table publication exhausted during texture finalization");
        r->finalized = image_table_registration_changed(&texture_table_registrations, r->pool, r->cell);
        texture_table_changed_locked(members);
    }
}

VkTextureTableCut *vk_texture_table_cut_locked(const dpool_t *pool_token) {
    NvnTexturePoolIdentity identity = nvn_texture_pool_publication_identity(pool_token);
    if (!identity.incarnation) return NULL;
    TextureTableMembers *members = texture_table_get_locked(identity);
    if (!members) return NULL;
    VkTextureTableCut *cut = members->published;
    if (!cut) {
        cut = calloc(1, sizeof *cut);
        if (!cut) return NULL;
        if (image_table_registration_cut(&texture_table_registrations, &cut->registrations) != RC_REGISTRY_OK) {
            free(cut);
            return NULL;
        }
        cut->members = members;
        cut->references = 1;
        members->references++;
        members->published = cut;
    }
    vk_texture_table_cut_retain_locked(cut);
    return cut;
}

uint64_t vk_texture_table_cut_publication(const VkTextureTableCut *cut) {
    return cut ? cut->registrations.publication : 0;
}

uint64_t vk_texture_table_cut_pool(const VkTextureTableCut *cut) {
    return cut ? cut->members->identity.incarnation : 0;
}

int vk_texture_table_cut_current_locked(const VkTextureTableCut *cut) {
    return cut && cut == cut->members->published;
}

static const ImageTableRegistration *texture_table_registration_at_locked(const VkTextureTableCut *cut, uint32_t cell,
                                                                          int *current) {
    if (current) *current = 0;
    if (!cut || cell >= cut->members->identity.count || cell >= VK_POOL_TEX) return NULL;
    const ImageTableRegistration *live = cut->members->current[cell];
    // Registration publication is assigned after the registry inserts the descriptor, while the
    // same lock excludes capture. A still-live registration with an earlier publication was live
    // at this cut as well. Scope lookup remains necessary after replacement or pool retirement.
    if (live && live->publication <= cut->registrations.publication) {
        if (current) *current = 1;
        return live;
    }
    if (vk_texture_table_cut_current_locked(cut)) return NULL;
    return image_table_registration_find(&texture_table_registrations,
        cut->members->identity.incarnation, cell, &cut->registrations);
}

int vk_texture_table_changes_locked(const VkTextureTableCut *old, const VkTextureTableCut *next,
                                    void (*visit)(uint32_t, void *), void *context) {
    return old && next && old->members == next->members && image_table_registration_changes(&texture_table_registrations,
        next->members->identity.incarnation, old->registrations.publication, next->registrations.publication, visit, context);
}

int vk_texture_table_live_changes_locked(const VkTextureTableCut *original,
                                         void (*visit)(uint32_t, void *), void *context) {
    return original && image_table_registration_changes(&texture_table_registrations,
        original->members->identity.incarnation, original->registrations.publication,
        texture_table_registrations.publication, visit, context);
}

void vk_texture_table_members_locked(const VkTextureTableCut *cut, void (*visit)(uint32_t, void *), void *context) {
    if (!cut) return;
    for (uint32_t group = 0; group < IMAGE_TABLE_MEMBERSHIP_WORDS; group++) {
        for (uint64_t remaining = cut->members->membership[group]; remaining; remaining &= remaining - 1) {
            uint32_t cell = group * 64 + (uint32_t)__builtin_ctzll(remaining);
            visit(cell, context);
        }
    }
}

int vk_texture_table_register(NvnTexturePoolIdentity identity, uint32_t cell, const tex_t *texture, const view_t *view) {
    if (!texture || !identity.incarnation || cell >= identity.count) return 0;
    // The Vulkan shader layout can address only the first VK_POOL_TEX cells.
    if (cell >= VK_POOL_TEX) return 1;
    lock();
    TextureTableMembers *members = texture_table_get_locked(identity);
    if (!members) { unlock(); return 0; }
    uint64_t mapping = nvn_gpu_only((uintptr_t)texture->mem) ? 0 : mem_mapping_serial();
    ImageTableRegistration *older = members->current[cell];
    if (older && older->mapping && texture->mem && texture->L.size &&
            (uintptr_t)older->descriptor.mem == (uintptr_t)texture->mem && older->descriptor.L.size == texture->L.size &&
            mem_mapping_range_unchanged((uintptr_t)texture->mem, texture->L.size, older->mapping)) mapping = older->mapping;
    uint64_t publication = texture_table_registrations.publication;
    const uint64_t prior_registration = older ? older->handle.id : 0;
    int published = image_table_registration_publish(&texture_table_registrations,
        identity.incarnation, cell, texture, view, mapping) == RC_REGISTRY_OK;
    if (published && texture_table_registrations.publication != publication) {
        ImageTableRegistration *current = image_table_registration_find(&texture_table_registrations,
            identity.incarnation, cell, NULL);
        if (!current || current->handle.id == prior_registration)
            rt_fatal("vk: texture table published without a new authored registration");
        members->current[cell] = current;
        texture_table_object_link(current);
        texture_table_changed_locked(members);
    }
    uint64_t bit = UINT64_C(1) << (cell % 64);
    if (published && !(members->membership[cell / 64] & bit)) {
        members->membership[cell / 64] |= bit;
        members->active++;
    }
    unlock();
    return published;
}

void vk_texture_table_retire_pool(NvnTexturePoolIdentity identity) {
    lock();
    TextureTableMembers **slot = texture_table_members_slot(identity.incarnation), *members = *slot;
    if (members) {
        *slot = members->next;
        for (uint32_t group = 0; group < IMAGE_TABLE_MEMBERSHIP_WORDS; group++) {
            for (uint64_t remaining = members->membership[group]; remaining; remaining &= remaining - 1) {
                uint32_t cell = group * 64 + (uint32_t)__builtin_ctzll(remaining);
                ImageTableRegistration *old = members->current[cell];
                if (!old) rt_fatal("vk: texture table lost an authored registration during retirement");
                members->current[cell] = NULL;
                if (image_table_registration_remove(&texture_table_registrations, identity.incarnation, cell,
                                                    old->descriptor.serial) != RC_REGISTRY_OK)
                    rt_fatal("vk: texture table lost an authored registration during retirement");
            }
        }
        texture_table_changed_locked(members);
        texture_table_members_release(members);
    }
    texture_table_retired_collect();
    unlock();
}
