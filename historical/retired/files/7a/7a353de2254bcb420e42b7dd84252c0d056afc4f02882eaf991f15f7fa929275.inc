typedef struct {
    uint64_t row_bytes, stride, rows, size;
    uint32_t row_length, image_height;
} BufferImagePitch;

enum { COPY_PITCH_OK, COPY_PITCH_INVALID, COPY_PITCH_OVERFLOW };

static int buffer_image_pitch(uint32_t w, uint32_t h, uint32_t layers, int bw, int bh, int bpb,
                              int64_t stride, BufferImagePitch *pitch) {
    if (!w || !h || !layers || bw <= 0 || bh <= 0 || bpb <= 0) return COPY_PITCH_INVALID;
    uint64_t blocks = ((uint64_t)w + (unsigned)bw - 1) / (unsigned)bw;
    uint64_t block_rows = ((uint64_t)h + (unsigned)bh - 1) / (unsigned)bh;
    uint64_t tight = blocks * (unsigned)bpb;
    uint64_t row = stride > 0 ? (uint64_t)stride : tight;
    if (row < tight || row % (unsigned)bpb) return COPY_PITCH_INVALID;
    uint64_t rows = block_rows * layers;
    if (row / (unsigned)bpb > UINT32_MAX / (unsigned)bw ||
        block_rows > UINT32_MAX / (unsigned)bh ||
        (rows > 1 && row > (UINT64_MAX - tight) / (rows - 1))) return COPY_PITCH_OVERFLOW;
    *pitch = (BufferImagePitch){tight, row, rows, (rows - 1) * row + tight,
        (uint32_t)(row / (unsigned)bpb) * (unsigned)bw, (uint32_t)block_rows * (unsigned)bh};
    return COPY_PITCH_OK;
}

static uint64_t buffer_image_runs(const BufferImagePitch *pitch) {
    return pitch->row_bytes == pitch->stride ? 1 : pitch->rows;
}

static uint64_t buffer_image_run_bytes(const BufferImagePitch *pitch) {
    return buffer_image_runs(pitch) == 1 ? pitch->size : pitch->row_bytes;
}

