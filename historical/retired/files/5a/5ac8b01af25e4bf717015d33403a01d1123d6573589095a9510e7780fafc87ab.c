#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "../copy_pitch.inc"

static void verify(uint32_t width, uint32_t height, uint32_t slices, uint32_t bytes,
                   uint32_t stride, uint64_t row_bytes, uint64_t envelope, uint64_t run_count) {
    BufferImagePitch pitch;
    assert(buffer_image_pitch(width, height, slices, 1, 1, bytes, stride, &pitch) == COPY_PITCH_OK);
    assert(pitch.row_bytes == row_bytes && pitch.size == envelope && pitch.rows == (uint64_t)height*slices);
    assert(pitch.row_length == pitch.stride/bytes && pitch.image_height == height);
    assert(buffer_image_runs(&pitch) == run_count);
    const uint64_t run_bytes = buffer_image_run_bytes(&pitch);
    assert(run_count*run_bytes == row_bytes*height*slices);
    assert((run_count-1)*pitch.stride+run_bytes == envelope);
}

int main(void) {
    verify(32, 32, 32, 4, 0, 128, 131072, 1);
    verify(1920, 1080, 1, 1, 0, 1920, 2073600, 1);
    verify(1920, 1080, 1, 4, 0, 7680, 8294400, 1);
    verify(7, 5, 3, 4, 40, 28, 588, 15);
    verify(7, 1, 1, 4, 40, 28, 28, 1);
    BufferImagePitch pitch;
    assert(buffer_image_pitch(9, 7, 2, 4, 4, 8, 32, &pitch) == COPY_PITCH_OK);
    assert(pitch.row_bytes == 24 && pitch.row_length == 16 && pitch.image_height == 8 &&
           pitch.rows == 4 && pitch.size == 120 && buffer_image_runs(&pitch) == 4);
    assert(buffer_image_pitch(7, 5, 3, 1, 1, 4, 27, &pitch) == COPY_PITCH_INVALID);
    assert(buffer_image_pitch(7, 5, 3, 1, 1, 4, 33, &pitch) == COPY_PITCH_INVALID);
    assert(buffer_image_pitch(1, 1, 0, 1, 1, 4, 0, &pitch) == COPY_PITCH_INVALID);
    assert(buffer_image_pitch(1, UINT32_MAX, UINT32_MAX, 1, 1, 4, 1LL<<30, &pitch) == COPY_PITCH_OVERFLOW);
    puts("10 copy pitch cases passed");
}
