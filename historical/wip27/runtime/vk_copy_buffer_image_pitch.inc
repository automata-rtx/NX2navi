// Pitch is expressed in guest bytes and converted to the Vulkan block-row dimensions.
// Trailing padding after the last row is outside the footprint; padding between rows is not content.
typedef struct {
    uint64_t row_bytes, stride, rows, size;
    uint32_t row_length, image_height;
} BufferImagePitch;

enum { COPY_PITCH_OK, COPY_PITCH_INVALID, COPY_PITCH_OVERFLOW };
enum { COPY_PUBLIC_ROW_LIMIT = 4096 };

static int buffer_image_pitch(uint32_t width, uint32_t height, uint32_t slices,
                              int block_width, int block_height, int block_bytes,
                              int64_t stride, BufferImagePitch *pitch) {
    if (!width || !height || !slices || block_width <= 0 || block_height <= 0 || block_bytes <= 0)
        return COPY_PITCH_INVALID;
    const uint64_t blocks = ((uint64_t)width + (unsigned)block_width - 1) / (unsigned)block_width;
    const uint64_t slice_rows = ((uint64_t)height + (unsigned)block_height - 1) / (unsigned)block_height;
    const uint64_t row_bytes = blocks * (unsigned)block_bytes;
    const uint64_t row_pitch = stride > 0 ? (uint64_t)stride : row_bytes;
    if (row_pitch < row_bytes || row_pitch % (unsigned)block_bytes) return COPY_PITCH_INVALID;
    const uint64_t rows = slice_rows * slices;
    if (row_pitch / (unsigned)block_bytes > UINT32_MAX / (unsigned)block_width ||
        slice_rows > UINT32_MAX / (unsigned)block_height ||
        (rows > 1 && row_pitch > (UINT64_MAX - row_bytes) / (rows - 1))) return COPY_PITCH_OVERFLOW;
    *pitch = (BufferImagePitch){row_bytes, row_pitch, rows, (rows - 1) * row_pitch + row_bytes,
        (uint32_t)(row_pitch / (unsigned)block_bytes) * (unsigned)block_width,
        (uint32_t)slice_rows * (unsigned)block_height};
    return COPY_PITCH_OK;
}

// Tight rows and slices are one GPU/guest span. Padded rows remain distinct for public visibility.
static uint64_t buffer_image_runs(const BufferImagePitch *pitch) {
    return pitch->stride == pitch->row_bytes ? 1 : pitch->rows;
}

static uint64_t buffer_image_run_bytes(const BufferImagePitch *pitch) {
    return buffer_image_runs(pitch) == 1 ? pitch->size : pitch->row_bytes;
}
