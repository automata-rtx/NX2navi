typedef void (*VkExecNativeInputCopyRecord)(uint64_t fence, void *context);
enum { VK_EXEC_NATIVE_INPUT_COPY_LIMIT = 16, VK_EXEC_NATIVE_INPUT_WORD_LIMIT = 16 };
typedef struct {
    const VkMemSpan *span;
    VkMemSpanCapture *capture;
    const RcInterval *ranges;
    uint32_t range_count;
    VkBuffer snapshot;
    VkDeviceSize bytes;
    const VkBufferCopy *words;
    uint32_t word_count;
} VkExecNativeInputCopy;
VkSyncProgressResult vk_exec_copy_native_inputs(VkExec *, RcRegistryPosition,
    const VkExecNativeInputCopy *, uint32_t count, VkBuffer readback, VkExecNativeInputCopyRecord, void *context);
