#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t VkImage, VkImageView, VmaAllocation, VkCommandBuffer;
typedef int VkResult;
enum { VK_SUCCESS, VK_NOT_READY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
       VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, VK_IMAGE_TYPE_2D, VK_FORMAT_R16G16B16A16_SFLOAT,
       VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_STORAGE_BIT = 16, VK_IMAGE_USAGE_TRANSFER_SRC_BIT = 32,
       VK_IMAGE_LAYOUT_UNDEFINED = 0, VK_IMAGE_LAYOUT_GENERAL = 1, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
       VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, VK_IMAGE_VIEW_TYPE_2D,
       VK_IMAGE_ASPECT_COLOR_BIT, VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
       VK_ACCESS_2_MEMORY_READ_BIT = 16, VK_ACCESS_2_MEMORY_WRITE_BIT = 32, VK_QUEUE_FAMILY_IGNORED,
       VK_STRUCTURE_TYPE_DEPENDENCY_INFO, RC_BUDGET_TEXTURE };
typedef struct { uint32_t width, height, depth; } Extent;
typedef struct { unsigned aspect, level, levels, layer, layers; } Range;
typedef struct {
    unsigned sType, imageType, format, mipLevels, arrayLayers, samples, tiling, usage, initialLayout;
    Extent extent;
} VkImageCreateInfo;
typedef struct { unsigned usage; } VmaAllocationCreateInfo;
typedef struct { unsigned sType, viewType, format; VkImage image; Range subresourceRange; } VkImageViewCreateInfo;
typedef struct {
    unsigned sType, dstStageMask, dstAccessMask, oldLayout, newLayout, srcQueueFamilyIndex, dstQueueFamilyIndex;
    VkImage image; Range subresourceRange;
} VkImageMemoryBarrier2;
typedef struct {
    unsigned sType, imageMemoryBarrierCount;
    const VkImageMemoryBarrier2 *pImageMemoryBarriers;
} VkDependencyInfo;
typedef struct { int selected; } RcVmaDependency;
typedef struct { int ready; } RcBudgetReadiness;
typedef struct { int producer, required; RcVmaDependency *dependency; } RcVmaRequest;
typedef struct { int device, vma; } VkCtx;
static struct {
    VkImage out; VkImageView out_view; VmaAllocation out_alloc;
    uint32_t ow, oh, refused_w, refused_h;
    RcVmaDependency retry;
} TM;
static VkCtx context = {1, 2};
static int pressure, view_failure, retry_ready, attempts, next_image = 1, barrier_open, barriers, destroys, retires, views_retired;
static VkImage last_barrier;
static VkCtx *vk_ctx(void) { return &context; }
static void resource_core_budget_readiness(int required, RcBudgetReadiness *ready) {
    assert(!required);
    *ready = (RcBudgetReadiness){retry_ready};
}
static int resource_core_vma_dependency_ready(const RcVmaDependency *retry, const RcBudgetReadiness *ready) {
    assert(retry->selected);
    return ready->ready;
}
static VkResult resource_core_vma_create_image(const RcVmaRequest *request, int allocator, const VkImageCreateInfo *ci,
        const VmaAllocationCreateInfo *ai, VkImage *image, VmaAllocation *allocation, void *info, void *status) {
    assert(allocator == context.vma && !info && !status && !request->required && request->producer == RC_BUDGET_TEXTURE);
    assert(ai->usage == VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE && ci->extent.width && ci->extent.height);
    attempts++;
    if (pressure) {
        request->dependency->selected = 1;
        return VK_NOT_READY;
    }
    *image = next_image++;
    *allocation = *image + 100;
    return VK_SUCCESS;
}
static VkResult vkCreateImageView(int device, const VkImageViewCreateInfo *ci, void *callbacks, VkImageView *view) {
    assert(device == context.device && ci->image && !callbacks);
    if (view_failure) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    *view = ci->image + 1000;
    return VK_SUCCESS;
}
static void resource_core_vma_destroy_image(int allocator, VkImage image, VmaAllocation allocation) {
    assert(allocator == context.vma && allocation == image + 100 && image != TM.out);
    destroys++;
}
static VkCommandBuffer vk_upload_begin(void) { assert(!barrier_open++); return 99; }
static void vkCmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *di) {
    assert(cb == 99 && barrier_open == 1 && di->imageMemoryBarrierCount == 1);
    const VkImageMemoryBarrier2 *event = di->pImageMemoryBarriers;
    assert(event->oldLayout == VK_IMAGE_LAYOUT_UNDEFINED && event->newLayout == VK_IMAGE_LAYOUT_GENERAL);
    last_barrier = event->image;
    barriers++;
}
static void vk_upload_end(void) { assert(barrier_open-- == 1); }
static void vk_defer_view(VkImageView view) { assert(!barrier_open && view == TM.out + 1000); views_retired++; }
static void vk_defer_image(VkImage image, VmaAllocation allocation) {
    assert(!barrier_open && TM.out == image && last_barrier != TM.out && allocation == image + 100);
    retires++;
}

static int tm_out(uint32_t w, uint32_t h) {
    if (TM.out && TM.ow == w && TM.oh == h) return 1;
    VkCtx *c = vk_ctx();
    VkImage image;
    VmaAllocation allocation;
    VkImageView view;
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (TM.retry.selected && TM.refused_w == w && TM.refused_h == h) {
        RcBudgetReadiness current;
        resource_core_budget_readiness(0, &current);
        if (!resource_core_vma_dependency_ready(&TM.retry, &current)) return 0;
    }
    TM.retry = (RcVmaDependency){0};
    const RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = 0, .dependency = &TM.retry};
    const VkResult result = resource_core_vma_create_image(&request, c->vma, &ii, &ai, &image, &allocation, NULL, NULL);
    if (result != VK_SUCCESS) {
        TM.refused_w = w;
        TM.refused_h = h;
        if (result != VK_NOT_READY) TM.retry = (RcVmaDependency){0};
        return 0;
    }
    TM.retry = (RcVmaDependency){0};
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(c->device, &vi, NULL, &view) != VK_SUCCESS) {
        resource_core_vma_destroy_image(c->vma, image, allocation);
        return 0;
    }
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    // The image layout is prepared in the upload prefix even if this render part is abandoned.
    VkCommandBuffer upload = vk_upload_begin();
    vkCmdPipelineBarrier2(upload, &d);
    vk_upload_end();
    if (TM.out) {
        vk_defer_view(TM.out_view);
        vk_defer_image(TM.out, TM.out_alloc);
    }
    TM.out = image;
    TM.out_alloc = allocation;
    TM.out_view = view;
    TM.ow = w;
    TM.oh = h;
    return 1;
}


int main(void) {
    assert(tm_out(100, 80) && attempts == 1 && TM.out == 1 && barriers == 1);
    assert(tm_out(100, 80) && attempts == 1 && TM.out == 1 && barriers == 1);
    pressure = 1;
    assert(!tm_out(110, 90) && attempts == 2 && TM.out == 1 && !retires);
    assert(!tm_out(110, 90) && attempts == 2 && TM.out == 1 && !retires);
    assert(tm_out(100, 80) && attempts == 2 && TM.out == 1);
    pressure = 0;
    retry_ready = 1;
    view_failure = 1;
    assert(!tm_out(110, 90) && attempts == 3 && destroys == 1 && TM.out == 1 && !retires && barriers == 1);
    view_failure = 0;
    assert(tm_out(110, 90) && attempts == 4 && TM.out == 3 && views_retired == 1 && retires == 1 && barriers == 2);
    assert(tm_out(110, 90) && attempts == 4 && TM.out == 3 && barriers == 2);
    puts("Concrete budget ownership passed reuse, scoped pressure, failed view, ordered resize and upload-prefix setup.");
    return 0;
}

