#include "resource_core_vma.h"
#include "vk_regular_buffer.h"

enum { RECLAIM_W = 260, RECLAIM_ROW = 264, RECLAIM_OFFSET = 4096,
       RECLAIM_BYTES = RECLAIM_OFFSET + RECLAIM_W * RECLAIM_ROW * 4 + 64 };

static void *reclaim_dormant;
static uint32_t reclaim_domain;
static uint64_t reclaim_eligible, reclaim_returned;
static int reclaim_armed, reclaim_probe_active, reclaim_failure;

int focused_reclaim_dedicated(void) { return reclaim_probe_active; }

void focused_reclaim_arena_destroyed(const void *owner) {
    if (__atomic_load_n(&reclaim_armed, __ATOMIC_ACQUIRE) && owner == reclaim_dormant)
        __atomic_store_n(&reclaim_returned, reclaim_eligible, __ATOMIC_RELEASE);
}

int focused_reclaim_sample(uint32_t *domain, uint64_t *released) {
    if (!__atomic_load_n(&reclaim_armed, __ATOMIC_ACQUIRE)) return 0;
    *domain = reclaim_domain;
    *released = __atomic_load_n(&reclaim_returned, __ATOMIC_ACQUIRE);
    return 1;
}

int focused_reclaim_check_refusal(const VkImageCreateInfo *image) {
    return reclaim_probe_active && reclaim_failure && image->extent.width == RECLAIM_W &&
        image->extent.height == RECLAIM_W && image->format == VK_FORMAT_R8G8B8A8_UNORM;
}

typedef struct { VkBuffer held, report; VkImage image; } ReclaimRead;

static void reclaim_barrier(VkCommandBuffer command, VkPipelineStageFlags2 source, VkAccessFlags2 access,
                            VkPipelineStageFlags2 target, VkAccessFlags2 use) {
    const VkMemoryBarrier2 memory = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = source, .srcAccessMask = access, .dstStageMask = target, .dstAccessMask = use};
    const VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &memory};
    vkCmdPipelineBarrier2(command, &dependency);
}

static void focused_reclaim_record(VkCommandBuffer command, void *arg) {
    const ReclaimRead *r = arg;
    reclaim_barrier(command, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkBufferCopy still_held = {0, 0, 32};
    vkCmdCopyBuffer(command, r->held, r->report, 1, &still_held);
    if (r->image) {
        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier2 image_barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = r->image, .subresourceRange = range};
        const VkDependencyInfo image_dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &image_barrier};
        vkCmdPipelineBarrier2(command, &image_dep);
        const VkClearColorValue magenta = {.float32 = {1, 0, 1, 1}};
        vkCmdClearColorImage(command, r->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &magenta, 1, &range);
        image_barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        image_barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        image_barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        image_barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        image_barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkCmdPipelineBarrier2(command, &image_dep);
        const VkBufferImageCopy copy = {.bufferOffset = RECLAIM_OFFSET, .bufferRowLength = RECLAIM_ROW,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {RECLAIM_W, RECLAIM_W, 1}};
        vkCmdCopyImageToBuffer(command, r->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r->report, 1, &copy);
    }
    reclaim_barrier(command, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
}

static int focused_reclaim_test(const GfxBackend *backend, uint8_t *guest, unsigned mode) {
    extern void *focused_reclaim_create_arena(uint64_t, VkBuffer *, VmaAllocation *, uint8_t **);
    extern VkResult focused_reclaim_required_image(uint32_t, VkImage *, VmaAllocation *);
    extern void focused_reclaim_refresh(void);
    pool_t boot = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
                   .game_mem = guest + 0x800000, .size = 0x100000};
    CHECK(backend->pool_init(&boot) && vk_ctx(), "ordinary pool observes initialized Vulkan before the fixture");
    const VkCtx *ctx = vk_ctx();
    reclaim_probe_active = 1;
    reclaim_failure = mode == 3;
    const uint64_t arena_size = 8 * UINT64_C(1024) * 1024;
    VkBuffer first = VK_NULL_HANDLE, second = VK_NULL_HANDLE;
    VmaAllocation a = NULL, b = NULL, dst_alloc = NULL, image_alloc = NULL;
    uint8_t *held_bytes, *dormant_bytes;
    void *held = focused_reclaim_create_arena(arena_size, &first, &a, &held_bytes);
    void *candidate = focused_reclaim_create_arena(arena_size, &second, &b, &dormant_bytes);
    CHECK(held && candidate && a && b && first != second, "two live allocated snapshot arena owners");
    reclaim_dormant = candidate;
    VmaAllocationInfo held_info, dormant_info, report_info;
    vmaGetAllocationInfo(ctx->vma, a, &held_info);
    vmaGetAllocationInfo(ctx->vma, b, &dormant_info);
    CHECK(held_info.deviceMemory != dormant_info.deviceMemory && held_info.memoryType == dormant_info.memoryType,
          "dedicated physical allocations in the same selected memory type");
    memset(held_bytes, 0x71, 32);
    memset(dormant_bytes, 0x37, 32);
    CHECK(vmaFlushAllocation(ctx->vma, a, 0, 32) == VK_SUCCESS, "real held source visibility");

    ReclaimRead read = {.held = first};
    const VkBufferCreateInfo report = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = RECLAIM_BYTES,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo host = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT};
    const RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 1};
    CHECK(resource_core_vma_create_buffer(&request, ctx->vma, &report, &host, &read.report, &dst_alloc, &report_info,
                                         NULL) == VK_SUCCESS && report_info.pMappedData, "protected numeric output allocation");
    uint8_t *bytes = report_info.pMappedData;
    memset(bytes, 0xd4, RECLAIM_BYTES);
    CHECK(vmaFlushAllocation(ctx->vma, dst_alloc, 0, RECLAIM_BYTES) == VK_SUCCESS, "output guards visible before GPU");

    const uint32_t type = dormant_info.memoryType;
    const uint32_t heap = ctx->mem_props.memoryTypes[type].heapIndex;
    reclaim_domain = mode == 1 ? RC_BUDGET_COMMIT : RC_BUDGET_GPU_FIRST + heap;
    RcAdmissionVector charge;
    CHECK(resource_core_vma_allocation_cost(b, &charge) == RC_ADMISSION_OK &&
          (reclaim_eligible = charge.amount[reclaim_domain]) > 0, "selected dormant arena contributes to the exact pressure domain");
    if (!reclaim_failure) vk_regular_snapshot_release(candidate);
    __atomic_store_n(&reclaim_armed, 1, __ATOMIC_RELEASE);
    focused_reclaim_refresh();
    const VkResult allocated = focused_reclaim_required_image(heap, &read.image, &image_alloc);
    __atomic_store_n(&reclaim_armed, 0, __ATOMIC_RELEASE);
    focused_reclaim_refresh();
    const int expected = reclaim_failure ? allocated == VK_NOT_READY && !read.image && !image_alloc && !reclaim_returned :
        allocated == VK_SUCCESS && read.image && image_alloc && reclaim_returned == reclaim_eligible;
    printf("required-reclaim-alloc: mode=%u memory_type=%u domain=%u result=%d eligible=%llu returned=%llu\n",
           mode, type, reclaim_domain, (int)allocated, (unsigned long long)reclaim_eligible,
           (unsigned long long)reclaim_returned);
    if (!expected) {
        if (image_alloc) resource_core_vma_destroy_image(ctx->vma, read.image, image_alloc);
        resource_core_vma_destroy_buffer(ctx->vma, read.report, dst_alloc);
        vk_regular_snapshot_release(held);
        if (reclaim_failure) vk_regular_snapshot_release(candidate);
        backend->pool_fini(&boot);
        return 1;
    }
    CHECK(resource_core_vma_allocation_cost(a, &charge) == RC_ADMISSION_OK, "held original owner remains in the ledger");
    if (reclaim_failure)
        CHECK(resource_core_vma_allocation_cost(b, &charge) == RC_ADMISSION_OK, "second held owner remains in the ledger");

    const uint64_t fence = vk_sync_submit_own(focused_reclaim_record, &read);
    CHECK(fence && backend->fence_wait(fence, UINT64_C(5000000000)) &&
          vmaInvalidateAllocation(ctx->vma, dst_alloc, 0, RECLAIM_BYTES) == VK_SUCCESS,
          "actual GPU transfer completes and exposes only the requested rows");
    unsigned pixels = 0, guards = 0;
    for (unsigned i = 0; i < RECLAIM_BYTES; ++i) {
        const unsigned at = i >= RECLAIM_OFFSET ? i - RECLAIM_OFFSET : UINT32_MAX;
        const int pixel = !reclaim_failure && at / (RECLAIM_ROW * 4) < RECLAIM_W && at % (RECLAIM_ROW * 4) < RECLAIM_W * 4;
        static const uint8_t rgba[] = {255, 0, 255, 255};
        CHECK(bytes[i] == (i < 32 ? 0x71 : pixel ? rgba[at % 4] : 0xd4), "required allocation numeric or guard byte %u", i);
        if (pixel) ++pixels;
        else if (i >= 32) ++guards;
    }
    printf("required-reclaim-probe: mode=%u domain=%u bytes_released=%llu held=1 allocated=%d pixels=%u guard_bytes=%u\n",
           mode, reclaim_domain, (unsigned long long)reclaim_returned, (int)allocated, pixels / 4, guards);
    if (image_alloc) resource_core_vma_destroy_image(ctx->vma, read.image, image_alloc);
    resource_core_vma_destroy_buffer(ctx->vma, read.report, dst_alloc);
    reclaim_dormant = NULL;
    vk_regular_snapshot_release(held);
    if (reclaim_failure) vk_regular_snapshot_release(candidate);
    backend->pool_fini(&boot);
    return 0;
}
