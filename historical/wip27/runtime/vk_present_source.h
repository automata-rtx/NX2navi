#pragma once

typedef struct VkTexturePresentSource VkTexturePresentSource;

enum {
    PRESENT_WRITER_DRAW = 1,
    PRESENT_WRITER_CLEAR,
    PRESENT_WRITER_BUFFER_COPY,
    PRESENT_WRITER_IMAGE_COPY,
};

typedef struct {
    VkImage image, source_image;
    uint64_t scene, ordinal, fence, batch, program;
    VkRect2D rect;
    uint32_t kind, level, layer, layers, whole;
    uint32_t load, store;
} VkPresentWriter;

typedef struct {
    VkImage image;
    VkFormat format;
    uint32_t width, height;
    uint64_t id, texture_serial, native_owner;
    uint64_t recorded_through;
    VkPresentWriter writer, seed;
} VkPresentSourceInfo;

typedef enum {
    VK_PRESENT_SOURCE_UNSENT,
    VK_PRESENT_SOURCE_SUBMITTED,
    VK_PRESENT_SOURCE_UNCERTAIN,
} VkPresentSourceDisposition;

// Select the same representation as ordinary presentation while holding the owning texture lock.
// A null lease leaves the copied compatibility descriptor available to the caller.
VkTexturePresentSource *vk_texture_present_capture(const tex_t *texture, uint64_t frame, VkTexImage *selected);
VkPresentSourceInfo vk_texture_present_source_info(const VkTexturePresentSource *source);
void vk_texture_present_release(VkTexturePresentSource *source);
int vk_texture_present_trace(uint64_t frame);
int vk_present_observe_on(void);
int vk_present_observe_initialized(void);
void vk_present_window_observe(const tex_t *);
void vk_present_writer_observe(const tex_t *, const VkPresentWriter *);
int vk_present_writer_fate(uint64_t);

// The caller owns an unsent lease. A successful or uncertain graphics submit takes it through *source.
VkPresentSourceDisposition vk_present_blit_owned(VkImage image, VkImageLayout layout, VkFormat format,
    int width, int height, const int crop[4], uint64_t frame, VkTexturePresentSource **source);
void vk_present_sources_finish(void);

// Called only with live independent texture storage selected under the texture lock.
struct VkNativeImageHold *vk_native_image_acquire_owned(VkImage image);
uint64_t vk_sync_handed_final_fence(void);
