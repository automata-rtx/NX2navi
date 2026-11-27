#pragma once

// Pixel coverage of the two conditional stores in the attested direct compute shader.
typedef struct {
    uint32_t x, y, width, height;
    int full;
} VkNativeOutputCoverage;

static inline int vk_native_output_coverage(const int32_t control[4], const uint32_t groups[3],
        uint32_t width, uint32_t height, VkNativeOutputCoverage *out) {
    if (!groups[0] || !groups[1] || groups[2] != 1 ||
        groups[0] > INT32_MAX / 16 || groups[1] > INT32_MAX / 16 ||
        !width || !height || control[0] < 0 || control[1] < 0 ||
        control[2] < 0 || control[3] < 0) return 0;
    uint32_t x = (uint32_t)control[2], y = (uint32_t)control[3];
    uint32_t w = (uint32_t)control[0] + 1, h = (uint32_t)control[1] + 1;
    if (w > groups[0] * 16) w = groups[0] * 16;
    if (h > groups[1] * 16) h = groups[1] * 16;
    if (x >= width || w > width - x || y >= height || h > height - y) return 0;
    *out = (VkNativeOutputCoverage){x, y, w, h, !x && !y && w == width && h == height};
    return 1;
}

enum { VK_NATIVE_OUTPUT_NONE, VK_NATIVE_OUTPUT_P102 };
enum { VK_NATIVE_OUTPUT_ACTIVE = 1, VK_NATIVE_OUTPUT_HANDED, VK_NATIVE_OUTPUT_COMPLETED };
int vk_pipeline_native_output_recipe(const VkPipeInfo *);
