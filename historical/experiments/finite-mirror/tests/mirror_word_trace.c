#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef struct { uint64_t offset; } VkDescriptorBufferInfo;
typedef struct {
    VkDescriptorBufferInfo descriptor;
    struct { uint64_t mapping; struct { uint64_t backing; } range; } interval;
} VkRegularDeviceRead;
typedef struct { uint64_t epoch, point, part; } RcRegistryGraphicsStamp;
typedef struct { unsigned unused; uint32_t mirror_word_head; int twin; } PoolRec;
typedef struct { uint32_t part, trace_head, submission; uint8_t sources; } MirrorCopyFact;
enum { MIRROR_SOURCE_IMPORT = 1, MIRROR_SOURCE_SNAPSHOT = 2 };
static uint32_t msub;
static int mirror_origin_lock;

static void plat_mutex_lock(int *lock) { assert(!*lock); *lock = 1; }
static void plat_mutex_unlock(int *lock) { assert(*lock); *lock = 0; }
static int vk_texture_effect_part_status(uint32_t part, RcRegistryGraphicsStamp *stamp) {
    *stamp = (RcRegistryGraphicsStamp){1, 1, 1};
    return (int)part - 2;
}

#include "vk_mirror_word_trace.h"
#include "vk_mirror_word_trace.inc"

int main(void) {
    PoolRec pool = {0};
    VkRegularDeviceRead read = {{124}, {42, {19}}};
    msub = 10;
    VkMirrorWordTrace initial = mirror_word_probe(&pool, &read, VK_MIRROR_WORD_READY, 0, NULL);
    assert(initial.interval_id && vk_mem_mirror_word_trace_result(initial.ticket).generation == 0);

    VkMirrorWordTrace probe = mirror_word_probe(&pool, &read, VK_MIRROR_WORD_PENDING, 1, NULL);
    assert(probe.interval_id == initial.interval_id && probe.outcome == VK_MIRROR_WORD_AWAITING);
    MirrorCopyFact wrong = {.submission = 11};
    mirror_word_copy(&pool, &wrong, 124, 128, MIRROR_SOURCE_IMPORT);
    assert(!wrong.trace_head && vk_mem_mirror_word_trace_result(probe.ticket).outcome == VK_MIRROR_WORD_AWAITING);
    MirrorCopyFact copy = {.submission = 10, .part = 2};
    mirror_word_copy(&pool, &copy, 100, 124, MIRROR_SOURCE_IMPORT);
    assert(!copy.trace_head);
    mirror_word_copy(&pool, &copy, 124, 126, MIRROR_SOURCE_IMPORT);
    assert(vk_mem_mirror_word_trace_result(probe.ticket).outcome == VK_MIRROR_WORD_PARTIAL);
    mirror_word_copy(&pool, &copy, 125, 130, MIRROR_SOURCE_SNAPSHOT);
    assert(vk_mem_mirror_word_trace_result(probe.ticket).outcome == VK_MIRROR_WORD_RECORDED);
    copy.part = 3;
    VkMirrorWordTrace joined = vk_mem_mirror_word_trace_result(probe.ticket);
    assert(joined.outcome == VK_MIRROR_WORD_HANDED && joined.source == VK_MIRROR_WORD_COPY_MIXED && joined.generation);
    mirror_word_finish_fact(&copy);
    ++msub;
    VkMirrorWordTrace kept = mirror_word_probe(&pool, &read, VK_MIRROR_WORD_READY, 0, NULL);
    VkMirrorWordTrace repeat = vk_mem_mirror_word_trace_result(kept.ticket);
    assert(repeat.generation == joined.generation && repeat.stability == VK_MIRROR_WORD_REPEAT_SAME);

    // A later overlapping copy without a matching sample loses the retained observation.
    MirrorCopyFact later = {.submission = 11, .part = 4};
    mirror_word_copy(&pool, &later, 127, 128, MIRROR_SOURCE_IMPORT);
    VkMirrorWordTrace replaced = mirror_word_probe(&pool, &read, VK_MIRROR_WORD_READY, 0, NULL);
    assert(replaced.outcome == VK_MIRROR_WORD_SUPERSEDED && !replaced.generation);
    assert(vk_mem_mirror_word_trace_result(kept.ticket).generation == joined.generation);

    VkMirrorWordTrace pending = mirror_word_probe(&pool, &read, VK_MIRROR_WORD_PENDING, 1, NULL);
    mirror_word_copy(&pool, &later, 124, 128, MIRROR_SOURCE_SNAPSHOT);
    assert(vk_mem_mirror_word_trace_result(pending.ticket).outcome == VK_MIRROR_WORD_COMPLETED);
    mirror_word_finish_fact(&later);
    mirror_word_write(&pool, 126, 1);
    replaced = mirror_word_probe(&pool, &read, VK_MIRROR_WORD_READY, 0, NULL);
    assert(replaced.outcome == VK_MIRROR_WORD_SUPERSEDED && !replaced.generation);

    MirrorCopyFact abandoned = {.submission = 11, .part = 1, .sources = MIRROR_SOURCE_IMPORT};
    pending = mirror_word_probe(&pool, &read, VK_MIRROR_WORD_PENDING, 0, &abandoned);
    mirror_word_finish_fact(&abandoned);
    joined = vk_mem_mirror_word_trace_result(pending.ticket);
    assert(joined.outcome == VK_MIRROR_WORD_DISCARDED && !joined.generation);
    read.interval.mapping++;
    assert(mirror_word_probe(&pool, &read, VK_MIRROR_WORD_GAP, 0, NULL).interval_id != initial.interval_id);
    assert(!vk_mem_mirror_word_trace_result(MIRROR_WORD_TRACE_LIMIT + 1).status);
    puts("Exact mirror word copy overlap, queue disposition, supersession, and mapping passed.");
}
