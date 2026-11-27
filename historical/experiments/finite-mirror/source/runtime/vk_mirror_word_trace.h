#ifndef VK_MIRROR_WORD_TRACE_H
#define VK_MIRROR_WORD_TRACE_H

enum { VK_MIRROR_WORD_NONE, VK_MIRROR_WORD_PENDING, VK_MIRROR_WORD_READY, VK_MIRROR_WORD_GAP, VK_MIRROR_WORD_UNKNOWN };
enum { VK_MIRROR_WORD_COPY_UNKNOWN, VK_MIRROR_WORD_COPY_IMPORT, VK_MIRROR_WORD_COPY_SNAPSHOT, VK_MIRROR_WORD_COPY_MIXED };
enum {
    VK_MIRROR_WORD_UNJOINED, VK_MIRROR_WORD_AWAITING, VK_MIRROR_WORD_RECORDED,
    VK_MIRROR_WORD_HANDED, VK_MIRROR_WORD_COMPLETED, VK_MIRROR_WORD_DISCARDED,
    VK_MIRROR_WORD_PARTIAL, VK_MIRROR_WORD_SUPERSEDED,
};
enum { VK_MIRROR_WORD_REPEAT_UNKNOWN, VK_MIRROR_WORD_REPEAT_SAME, VK_MIRROR_WORD_REPEAT_DIFFERENT };

// The generation labels the tracked copy, never the bytes. Equal generations are not a byte equality proof.
typedef struct {
    uint64_t interval_id, generation;
    uint32_t ticket;
    uint8_t status, source, outcome, stability;
} VkMirrorWordTrace;

VkMirrorWordTrace vk_mem_mirror_word_trace(const VkRegularDeviceRead *, VkDescriptorBufferInfo selected, uint64_t byte_offset);
VkMirrorWordTrace vk_mem_mirror_word_trace_result(uint32_t ticket);

#endif
