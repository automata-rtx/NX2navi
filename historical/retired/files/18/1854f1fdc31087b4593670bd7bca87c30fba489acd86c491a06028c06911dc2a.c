#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "donor-adapter/buffer_image_pitch.inc"

static void check(int good) {
    if (!good) abort();
}

int main(void) {
    BufferImagePitch p;
    check(buffer_image_pitch(37, 23, 2, 1, 1, 4, 180, &p) == COPY_PITCH_OK);
    check(p.row_bytes == 148 && p.stride == 180 && p.rows == 46 && p.size == 8248 &&
          p.row_length == 45 && p.image_height == 23);
    check(buffer_image_runs(&p) == 46 && buffer_image_run_bytes(&p) == 148);
    unsigned char report[8312];
    memset(report, 0xd4, sizeof report);
    for (uint64_t run = 0; run < buffer_image_runs(&p); ++run)
        memset(report + 32 + run * p.stride, (unsigned char)(run + 1), (size_t)buffer_image_run_bytes(&p));
    for (size_t i = 0; i < sizeof report; ++i) {
        uint8_t expect = 0xd4;
        if (i >= 32 && i < 32 + p.size) {
            const uint64_t offset = i - 32;
            if (offset % p.stride < p.row_bytes) expect = (uint8_t)(offset / p.stride + 1);
        }
        check(report[i] == expect);
    }
    check(buffer_image_pitch(37, 23, 2, 1, 1, 4, 0, &p) == COPY_PITCH_OK);
    check(buffer_image_runs(&p) == 1 && p.size == 6808 && buffer_image_run_bytes(&p) == 6808);
    check(buffer_image_pitch(13, 9, 3, 4, 4, 16, 96, &p) == COPY_PITCH_OK &&
          p.row_bytes == 64 && p.rows == 9 && p.size == 832 && p.row_length == 24 && p.image_height == 12);
    check(buffer_image_pitch(37, 23, 1, 1, 1, 4, 149, &p) == COPY_PITCH_INVALID);
    check(buffer_image_pitch(37, 23, 1, 1, 1, 4, 144, &p) == COPY_PITCH_INVALID);
    check(buffer_image_pitch(UINT32_MAX, UINT32_MAX, UINT32_MAX, 1, 1, 4, INT64_MAX - 3, &p) == COPY_PITCH_OVERFLOW);
    check(buffer_image_pitch(UINT32_MAX, UINT32_MAX, 1, 4, 4, 16, 0, &p) == COPY_PITCH_OVERFLOW);
    return 0;
}
