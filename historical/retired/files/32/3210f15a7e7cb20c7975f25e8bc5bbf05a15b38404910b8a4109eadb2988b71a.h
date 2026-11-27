#pragma once

#include <stdint.h>

static inline uint64_t regular_index_size(int type, uint32_t count) {
    return type >= 0 && type <= 2 && count ? (uint64_t)count << type : 0;
}

static inline void regular_index_widen(uint16_t *destination, const uint8_t *source, uint64_t count, int restart) {
    for (uint64_t i = 0; i < count; i++)
        destination[i] = restart && source[i] == UINT8_MAX ? UINT16_MAX : source[i];
}

