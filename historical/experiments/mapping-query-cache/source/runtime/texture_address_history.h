#pragma once

#include "vk_texture_table.h"

int vk_texture_table_address_history_begin(VkTextureTableAddressBatch *, int use_history);
void vk_texture_table_address_history_end(VkTextureTableAddressBatch *);
int vk_texture_table_mapping_cache_begin(void);
void vk_texture_table_mapping_cache_end(void);
int vk_texture_table_selection_history_locked(const VkTextureTableCut *, uint32_t cell,
        uint64_t registration, VkTableSelection, RcSourceRange resolved, VkImage, const VkTextureTableViewHold *,
        VkTextureTableAddressBatch *, uint64_t *refreshed_serial, unsigned *refusal);
