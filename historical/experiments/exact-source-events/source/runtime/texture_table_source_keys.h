#pragma once

#include "vk_texture_table.h"

typedef void (*TextureTableSourceKeyVisit)(uint64_t address, uint64_t key, void *);

int vk_texture_table_source_keys_enable_locked(void);
int vk_texture_table_source_changes_keys_locked(uint64_t *, TextureTableSourceKeyVisit, void *);
uint64_t vk_texture_table_active_exact_key_locked(const VkTextureTableCut *, uint32_t cell, uint64_t registration,
                                                VkTableSelection);

static inline uint64_t texture_table_source_merge_key(uint64_t a, uint64_t b) {
    // A hash collision can only broaden another key's notification, never suppress its own.
    return a == b ? a : 0;
}

static inline int texture_table_source_disjoint(uint64_t registration_key, uint64_t event_key) {
    return registration_key && event_key && registration_key != event_key;
}
