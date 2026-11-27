#pragma once
#include "nvn_obj.h"

// Borrowed during the synchronous pool initialization callback. The key keeps its old object until success.
const pool_t *nvn_pool_setup_for(const pool_t *key);
uint64_t nvn_object_serial_cut(void);
int vk_pool_init_setup(pool_t *key, const pool_t *setup);
