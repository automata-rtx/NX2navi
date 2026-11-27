#pragma once

#include "resource_core_registry.h"

typedef enum {
    WRITER_PRESSURE_ROOM,
    WRITER_PRESSURE_GROWN,
    WRITER_PRESSURE_DRAIN,
} VkWriterPressure;

// The reserve changes storage only. It cannot settle a writer or authorize a read.
VkWriterPressure rc_registry_writer_relieve_pressure(RcRegistry *);

typedef struct {
    uint64_t scene, epoch, point;
} VkWriterCompletedPrefix;

static inline uint64_t vk_writer_completed_prefix_take(VkWriterCompletedPrefix *proof, uint64_t scene, uint64_t epoch) {
    if (!scene || !epoch || proof->scene != scene || proof->epoch != epoch) return 0;
    const uint64_t point = proof->point;
    *proof = (VkWriterCompletedPrefix){0};
    return point;
}

// Reuse an actual completed graphics marker from the current recording scene.
int vk_sync_reclaim_completed_writer_prefix(uint64_t scene);
int vk_sync_writer_results_idle(uint64_t scene);
