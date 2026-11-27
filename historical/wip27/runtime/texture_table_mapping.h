#pragma once

#include "resource_events.h"

enum { VK_TEXTURE_TABLE_REGION_SHIFT = 21 };
int vk_texture_table_gpu_mapping_events(uint64_t *cursor, ResourceEventVisit, void *);
