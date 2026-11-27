#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { VK_NAMED_RECORD_OFF, VK_NAMED_RECORD_ON, VK_NAMED_RECORD_ADAPTIVE };

static inline int vk_named_record_schedule(const char *value) {
    if (!value || !*value || !strcmp(value, "auto")) return VK_NAMED_RECORD_ADAPTIVE;
    if (!strcmp(value, "0") || !strcmp(value, "ab")) return VK_NAMED_RECORD_OFF;
    return VK_NAMED_RECORD_ON;
}

// A walk owns the immutable recording for as long as these offsets are in use.
typedef struct {
    const uint8_t *commands;
    size_t bytes, begin, end;
    int serial_tail;
} VkNamedRecordWalk;

static inline int vk_named_record_walk_start(VkNamedRecordWalk *walk, const void *begin, const void *end) {
    const uintptr_t base = (uintptr_t)walk->commands, lo = (uintptr_t)begin, hi = (uintptr_t)end;
    if (walk->serial_tail || !base || lo < base || hi <= lo || hi - base >= walk->bytes) return 0;
    walk->begin = lo - base;
    walk->end = hi - base;
    return 1;
}

static inline int vk_named_record_walk_finish(VkNamedRecordWalk *walk, int interrupted) {
    if (!walk) return 0;
    walk->serial_tail = interrupted != 0;
    return walk->serial_tail;
}

static inline const void *vk_named_record_walk_limit(VkNamedRecordWalk *walk, const void *at) {
    if (!walk->serial_tail) return NULL;
    const uintptr_t base = (uintptr_t)walk->commands, now = (uintptr_t)at;
    if (now < base || now - base < walk->begin || now - base >= walk->end) {
        walk->serial_tail = 0;
        return NULL;
    }
    return walk->commands + walk->end;
}
