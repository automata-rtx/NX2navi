typedef enum { POOL_INDEX_C0, POOL_INDEX_UNIFORM, POOL_INDEX_INLINE, POOL_INDEX_STORAGE } PoolIndexInputKind;

typedef struct {
    uint32_t refs;
    VkPreparedStaging readback;
    VkBuffer buffer;
    VmaAllocation allocation;
} PoolIndexSnapshot;

typedef struct {
    const GfxShaderRes *resource;
    p_bind_buf bound;
    VkDescriptorBufferInfo descriptor;
    VkUsnapLease lease;
    VkMemSpan span;
    VkMemSpanCapture *native;
    RcInterval *ranges;
    uint32_t range_count;
    PoolIndexSnapshot *snapshot;
    const uint8_t *bytes;
    uint32_t byte_offset, word;
    uint32_t offsets[16], words[16], word_count;
    int gpu_words_ready, recorded_copy;
    int stage, slot, recorded;
    PoolIndexInputKind kind;
} PoolIndexInput;

struct PoolIndexInputs {
    PoolIndexInput values[16];
    uint32_t count;
    int finite;
};
