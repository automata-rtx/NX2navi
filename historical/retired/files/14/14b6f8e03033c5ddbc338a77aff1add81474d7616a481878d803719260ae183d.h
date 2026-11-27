typedef void (*VkExecNativeInputCopyRecord)(uint64_t fence, void *context);
typedef struct {
    VkBuffer snapshot, readback;
    VkDeviceSize bytes;
    const VkBufferCopy *words;
    uint32_t word_count;
    VkExecNativeInputCopyRecord record;
    void *context;
} VkExecNativeInputCopy;
VkSyncProgressResult vk_exec_copy_native_input(VkExec *, const VkMemSpan *, VkMemSpanCapture *,
    const RcInterval *, uint32_t count, RcRegistryPosition read, const VkExecNativeInputCopy *);
