#pragma once

enum { GPU_OUTPUT_NONE, GPU_OUTPUT_DISCARD, GPU_OUTPUT_INIT_CLEAR, GPU_OUTPUT_CLEAR,
       GPU_OUTPUT_COPY_BUFFER, GPU_OUTPUT_COPY_IMAGE, GPU_OUTPUT_PARTIAL_COPY,
       GPU_OUTPUT_DISPATCH, GPU_OUTPUT_UNKNOWN };
enum { GPU_OUTPUT_BATCH_UNKNOWN, GPU_OUTPUT_BATCH_RECORDING, GPU_OUTPUT_BATCH_SEALED,
       GPU_OUTPUT_BATCH_HANDED, GPU_OUTPUT_BATCH_ABANDONED };

typedef struct {
    RcRegistryPosition position;
    uint64_t batch, fence, upload, revision;
    unsigned kind;
} VkGpuOutputEffect;

typedef struct {
    VkImage image;
    uint64_t birth, birth_mapping, batch, revision, registration, requested_serial, selected_serial;
    uint32_t requested_format, selected_format, requested_view;
    int mapping_still_birth;
    VkNativeMapping requested, selected;
    VkGpuOutputEffect seed, previous;
} VkGpuOutputObservation;

int vk_gpu_output_observer_on(void);
int vk_gpu_output_selection_locked(int slot, VkImage image, VkGpuOutputObservation *);
void vk_gpu_output_note(VkImage, unsigned kind, uint64_t upload);
int vk_gpu_output_batch_fate(uint64_t id);
