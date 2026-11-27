#pragma once

#include <stdint.h>
#include <vulkan/vulkan.h>

// Per-segment recorder tapes own copies of the same argument packets as the asynchronous recorder.
// Vulkan objects in the packets still belong to the original draw's scene and queue part.
typedef struct VkNamedRecordTape VkNamedRecordTape;
typedef struct {
    VkNamedRecordTape *tape;
    uint64_t elapsed_ns, worker_draws, indirect_draws;
    uint32_t first, last;
    int32_t done;
} VkNamedRecordJob;

#define VK_NAMED_RECORD_LANES 16u
// The single owner publishes at most one run of LANES jobs. It joins the run before reusing any queue or job slot.
typedef struct {
    uint64_t queued, taken;
    VkNamedRecordJob *slots[VK_NAMED_RECORD_LANES];
} VkNamedRecordQueue;

int vk_named_record_available(void);
void vk_named_record_begin(VkNamedRecordTape **, VkCommandBuffer);
void vk_named_record_detach(VkNamedRecordTape *);
void vk_named_record_note_indirect(VkCommandBuffer);
uint64_t vk_named_record_owner_ns(const VkNamedRecordTape *);
void vk_named_record_publish(VkNamedRecordQueue *, VkNamedRecordJob *);
int vk_named_record_pending(const VkNamedRecordQueue *);
int vk_named_record_take(VkNamedRecordQueue *);
