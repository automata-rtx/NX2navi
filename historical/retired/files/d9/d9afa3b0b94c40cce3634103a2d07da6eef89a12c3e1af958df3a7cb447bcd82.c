#include <assert.h>
#include <stdint.h>
#include <stdio.h>

enum { GPU_OUTPUT_BATCH_UNKNOWN, GPU_OUTPUT_BATCH_RECORDING, GPU_OUTPUT_BATCH_SEALED,
       GPU_OUTPUT_BATCH_HANDED, GPU_OUTPUT_BATCH_ABANDONED };
typedef struct { uint64_t id; } TextureUseBatch;
static TextureUseBatch active;
static TextureUseBatch *texture_use_active(uint64_t fence, int create) {
    assert(!create);
    return fence == 9 ? &active : NULL;
}

#include "vk_gpu_output_observer_batch.inc"

int main(void) {
    assert(!gpu_output_batch_track_locked(8));
    assert(!vk_gpu_output_batch_fate(0));
    active.id = 1;
    assert(gpu_output_batch_track_locked(9) == 1);
    assert(vk_gpu_output_batch_fate(1) == GPU_OUTPUT_BATCH_RECORDING);
    gpu_output_batch_transition(1, GPU_OUTPUT_BATCH_SEALED);
    assert(vk_gpu_output_batch_fate(1) == GPU_OUTPUT_BATCH_SEALED);
    gpu_output_batch_transition(1, GPU_OUTPUT_BATCH_HANDED);
    assert(vk_gpu_output_batch_fate(1) == GPU_OUTPUT_BATCH_HANDED);
    active.id = 65;
    assert(gpu_output_batch_track_locked(9) == 65);
    assert(vk_gpu_output_batch_fate(1) == GPU_OUTPUT_BATCH_UNKNOWN);
    gpu_output_batch_transition(1, GPU_OUTPUT_BATCH_HANDED);
    assert(vk_gpu_output_batch_fate(65) == GPU_OUTPUT_BATCH_RECORDING);
    gpu_output_batch_transition(65, GPU_OUTPUT_BATCH_ABANDONED);
    assert(vk_gpu_output_batch_fate(65) == GPU_OUTPUT_BATCH_ABANDONED);
    gpu_output_batch_transition(33, GPU_OUTPUT_BATCH_HANDED);
    assert(vk_gpu_output_batch_fate(33) == GPU_OUTPUT_BATCH_UNKNOWN);
    puts("Observed batch fate checks passed");
    return 0;
}
