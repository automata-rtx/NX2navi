#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define RC_REGISTRY_SINGLE_THREADED 1
#include "resource_core_registry.c"
#include "nvn_hmap.h"

enum { VK_POOL_TEX = 16 };
typedef struct { uint64_t incarnation; uint32_t count; } NvnTexturePoolIdentity;
typedef struct { NvnTexturePoolIdentity identity; } dpool_t;
static NvnTexturePoolIdentity nvn_texture_pool_publication_identity(const dpool_t *pool) { return pool->identity; }
typedef struct { void *mem; uint64_t serial; struct { uint64_t size; } L; } tex_t;
typedef struct { uint32_t view; } view_t;
typedef struct VkTextureTableCut VkTextureTableCut;

static int locked;
static void lock(void) { assert(!locked); locked = 1; }
static void unlock(void) { assert(locked); locked = 0; }
static int nvn_gpu_only(uintptr_t address) { return address > UINT32_MAX; }
static uint64_t mem_mapping_serial(void) { return 1; }
static int mem_mapping_range_unchanged(uintptr_t address, uint64_t size, uint64_t stamp) {
    return address && size && stamp == 1;
}
static _Noreturn void rt_fatal(const char *text) { puts(text); abort(); }

#include "texture_table_members_under_test.h"

static VkTextureTableCut *capture(const dpool_t *pool) {
    lock();
    VkTextureTableCut *cut = vk_texture_table_cut_locked(pool);
    unlock();
    assert(cut);
    return cut;
}

static void matches(const VkTextureTableCut *cut, uint32_t cell, uint64_t serial, unsigned is_live) {
    int current = -1;
    lock();
    const ImageTableRegistration *selected = texture_table_registration_at_locked(cut, cell, &current);
    unlock();
    assert((selected ? selected->descriptor.serial : 0) == serial && (unsigned)current == is_live);
}
static void mark(uint32_t cell, void *opaque) { *(uint32_t *)opaque |= UINT32_C(1) << cell; }

int main(void) {
    const dpool_t pool = {{1, 500}}, other = {{2, 4}};
    tex_t first = {(void *)(uintptr_t)4096, 70, {64}}, second = {(void *)(uintptr_t)8192, 71, {128}};
    tex_t replacement = first;
    replacement.serial = 99;
    VkTextureTableCut *blank = capture(&pool);
    assert(vk_texture_table_register(pool.identity, 0, &first, NULL));
    assert(vk_texture_table_register(pool.identity, 1, &second, NULL));
    assert(vk_texture_table_register(pool.identity, VK_POOL_TEX, &second, NULL));
    VkTextureTableCut *old = capture(&pool);
    assert(vk_texture_table_register(pool.identity, 0, &first, NULL));
    assert(old == capture(&pool));
    assert(vk_texture_table_register(pool.identity, 0, &replacement, NULL));
    VkTextureTableCut *latest = capture(&pool);
    assert(vk_texture_table_register(other.identity, 1, &first, NULL));
    VkTextureTableCut *other_cut = capture(&other);

    uint32_t affected = 0;
    lock();
    assert(vk_texture_table_live_changes_locked(old, mark, &affected) && affected == 1);
    affected = 0;
    assert(vk_texture_table_live_changes_locked(latest, mark, &affected) && !affected);
    texture_table_registrations.publication += IMAGE_TABLE_CHANGES + 1;
    assert(!vk_texture_table_live_changes_locked(old, mark, &affected) && !affected);
    texture_table_registrations.publication -= IMAGE_TABLE_CHANGES + 1;
    unlock();

    const uint64_t visits = rc_registry_stats(texture_table_registrations.registry).history_visits;
    for (unsigned i = 0; i < 32768; ++i) {
        matches(old, 1, 71, 1);
        matches(latest, 0, 99, 1);
    }
    assert(rc_registry_stats(texture_table_registrations.registry).history_visits == visits);
    matches(latest, VK_POOL_TEX, 0, 0);
    matches(other_cut, 4, 0, 0);
    matches(other_cut, 1, 70, 1);
    matches(old, 0, 70, 0);
    matches(blank, 0, 0, 0);
    assert(rc_registry_stats(texture_table_registrations.registry).history_visits > visits);

    lock();
    texture_table_finalize_object_locked(71);
    assert(texture_table_registration_at_locked(old, 1, NULL)->finalized);
    unlock();
    VkTextureTableCut *finalized = capture(&pool);
    assert(finalized != latest);
    matches(finalized, 1, 71, 1);
    vk_texture_table_retire_pool(pool.identity);
    affected = 0;
    lock();
    assert(vk_texture_table_live_changes_locked(finalized, mark, &affected) && affected == 3);
    unlock();
    matches(old, 0, 70, 0);
    matches(latest, 0, 99, 0);
    matches(finalized, 1, 71, 0);
    matches(other_cut, 1, 70, 1);
    vk_texture_table_retire_pool(other.identity);
    lock();
    vk_texture_table_cut_release_locked(blank);
    vk_texture_table_cut_release_locked(old);
    vk_texture_table_cut_release_locked(old);
    vk_texture_table_cut_release_locked(latest);
    vk_texture_table_cut_release_locked(finalized);
    vk_texture_table_cut_release_locked(other_cut);
    assert(!texture_table_registrations.registry);
    unlock();
    puts("65,536 live and unchanged historical reads used zero registry history visits. Replacement, finalization, absent slots and retired pools retained exact authored cuts.");
    puts("Actual live journal found original replacements and pool retirements, excluded unrelated pools and refused lost history.");
    return 0;
}
