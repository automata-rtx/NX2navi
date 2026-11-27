#include "resource_core_vma.h"

// The shader writes cell indices to this physical set's own mark range. Its retained authored cut and
// image manifest remain immutable until every recording which used this set has settled.
typedef struct {
    VkBuffer buffer;
    VmaAllocation allocation;
    uint32_t *mapped;
    VkTextureTableCut *cut;
    SubmissionMarkScope observation;
    uint64_t generation, checked_frame;
    uint32_t kinds;
    uint8_t bound, issued, budget_refused;
} NamedTableMarks;

static NamedTableMarks named_marks[POOL_SETS];

static void named_marks_descriptor(VkDescriptorSet set, VkBuffer buffer) {
    VkDescriptorBufferInfo existing = {buffer, 0, (VkDeviceSize)VK_POOL_TEX * sizeof(uint32_t)};
    VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
        .dstBinding = VK_POOL_MARK_BINDING, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &existing};
    vkUpdateDescriptorSets(vk_ctx()->device, 1, &write, 0, NULL);
}

static int named_marks_storage(NamedTableMarks *marks) {
    if (marks->buffer) return 1;
    VkCtx *ctx = vk_ctx();
    const RcVmaRequest request = {.producer = RC_BUDGET_OTHER};
    const VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)VK_POOL_TEX * sizeof(uint32_t), .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    const VmaAllocationCreateInfo allocation = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (resource_core_vma_create_buffer(&request, ctx->vma, &buffer, &allocation,
            &marks->buffer, &marks->allocation, &info, NULL) != VK_SUCCESS) return 0;
    marks->mapped = info.pMappedData;
    if (!marks->mapped) {
        resource_core_vma_destroy_buffer(ctx->vma, marks->buffer, marks->allocation);
        *marks = (NamedTableMarks){0};
        return 0;
    }
    memset(marks->mapped, 0, buffer.size);
    if (vmaFlushAllocation(ctx->vma, marks->allocation, 0, buffer.size) != VK_SUCCESS) {
        resource_core_vma_destroy_buffer(ctx->vma, marks->buffer, marks->allocation);
        *marks = (NamedTableMarks){0};
        return 0;
    }
    __atomic_add_fetch(&PL.named_mark_allocations, 1, __ATOMIC_RELEASE);
    return 1;
}

// No CPU map may be read or reset until the real combined-set leases have settled. Completed
// writes to this private zeroed storage belong to this one sealed scope, even after re-registration.
static void named_marks_harvest(int index) {
    NamedTableMarks *marks = &named_marks[index];
    if (!marks->cut || __atomic_load_n(&sampler_sets[index].lease.users, __ATOMIC_ACQUIRE)) return;
    VkCtx *ctx = vk_ctx();
    vk_texture_lock();
    if (__atomic_exchange_n(&marks->issued, 0, __ATOMIC_ACQ_REL) && marks->buffer && !marks->budget_refused) {
        const int valid = vmaInvalidateAllocation(ctx->vma, marks->allocation, 0, VK_WHOLE_SIZE) == VK_SUCCESS;
        const uint32_t kinds = __atomic_load_n(&marks->kinds, __ATOMIC_ACQUIRE);
        SubmissionMarkHarvest observed = submission_mark_harvest_begin(&marks->observation, SUB_MARK_SET, marks->generation, valid);
        if (observed.id && valid)
            submission_mark_set_apply_locked(&observed, marks->cut, PL.publication[index], kinds, marks->mapped);
        else vk_texture_table_apply_marks_locked(marks->cut, PL.publication[index], kinds, valid ? marks->mapped : NULL);
        submission_mark_harvest_end(&observed);
        memset(marks->mapped, 0, (size_t)VK_POOL_TEX * sizeof(uint32_t));
        if (vmaFlushAllocation(ctx->vma, marks->allocation, 0, VK_WHOLE_SIZE) != VK_SUCCESS)
            marks->budget_refused = 1;
    }
    vk_texture_table_cut_release_locked(marks->cut);
    marks->cut = NULL;
    marks->kinds = 0;
    vk_texture_unlock();
}

static void named_marks_destroy(int index, int device_idle) {
    NamedTableMarks *marks = &named_marks[index];
    named_marks_harvest(index);
    if (marks->cut) {
        if (!device_idle) rt_fatal("vk: destroying a pooled mark range with unsettled recordings");
        vk_texture_lock();
        vk_texture_table_cut_release_locked(marks->cut);
        vk_texture_unlock();
    }
    if (marks->buffer) {
        resource_core_vma_destroy_buffer(vk_ctx()->vma, marks->buffer, marks->allocation);
        __atomic_sub_fetch(&PL.named_mark_allocations, 1, __ATOMIC_RELEASE);
    }
    *marks = (NamedTableMarks){0};
}

static void named_marks_prepare(int index, int named, uint32_t kinds) {
    if (!PL.marks) return;
    NamedTableMarks *marks = &named_marks[index];
    if (!named) {
        if (marks->bound) {
            named_marks_harvest(index);
            if (marks->cut) rt_fatal("vk: changing a retained pooled mark descriptor");
            named_marks_descriptor(PL.sets[index], PL.marks);
            marks->bound = 0;
        }
        return;
    }
    if (marks->cut && marks->generation == named_table.sequence) return;
    named_marks_harvest(index);
    if (marks->cut) rt_fatal("vk: replacing a retained pooled mark scope");
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (!marks->buffer && (!marks->budget_refused || marks->checked_frame != frame)) {
        marks->budget_refused = !named_marks_storage(marks);
        marks->checked_frame = frame;
    }
    if (marks->budget_refused && marks->bound) {
        named_marks_descriptor(PL.sets[index], PL.marks);
        marks->bound = 0;
    } else if (!marks->budget_refused && !marks->bound) {
        named_marks_descriptor(PL.sets[index], marks->buffer);
        marks->bound = 1;
    }
    marks->generation = named_table.sequence;
    marks->kinds = 0;
    vk_texture_lock();
    marks->cut = named_table.cut;
    vk_texture_table_cut_retain_locked(marks->cut);
    // On optional allocation failure, decline only disuse retirement in this exact published scope.
    if (!marks->bound) vk_texture_table_apply_marks_locked(marks->cut, PL.publication[index], kinds, NULL);
    vk_texture_unlock();
}

static void named_marks_issue(int index, uint32_t kinds, RcRegistryPosition at, uint64_t fence, int graphics) {
    NamedTableMarks *marks = &named_marks[index];
    if (marks->bound) {
        submission_mark_issue(&marks->observation, at, fence, SUB_MARK_SET, graphics);
        __atomic_fetch_or(&marks->kinds, kinds, __ATOMIC_RELAXED);
        __atomic_store_n(&marks->issued, 1, __ATOMIC_RELEASE);
    } else __atomic_store_n(&PL.marks_named, 1, __ATOMIC_RELEASE);
}

static void named_marks_collect(void) {
    if (!PL.marks) return;
    for (int i = 0; i < PL.nsets; ++i) {
        if (!named_marks[i].cut) continue;
        named_marks_harvest(i);
    }
}
