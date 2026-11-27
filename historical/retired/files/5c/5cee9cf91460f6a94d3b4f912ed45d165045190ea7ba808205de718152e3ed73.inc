#include "focused_sampler_issue.h"
#if FOCUSED_SAMPLER_CORE
#include "nvn_sampler_publication.h"
#endif

static const dpool_t *focused_sampler_origin(const dpool_t *pool) {
#if FOCUSED_SAMPLER_CORE
    return nvn_sampler_publication_original(pool);
#else
    return pool;
#endif
}


static const dpool_t *focused_sampler_pool;
static FocusedSamplerIssue focused_sampler_records[VK_POOL_SETS + 4];
static unsigned focused_sampler_count;
static uint64_t focused_sampler_life[VK_POOL_SETS], focused_sampler_previous[VK_POOL_SETS];
static uint64_t focused_sampler_recycle_completed[VK_POOL_SETS];
static _Thread_local FocusedSamplerIssue focused_sampler_pending;

#if FOCUSED_SAMPLER_CORE
static VkSampler focused_sampler_native[POOL_SETS];

static void focused_sampler_descriptor_written(int index, VkSampler sampler) {
    focused_sampler_native[index] = sampler;
}
#endif

static VkSampler focused_sampler_handle(int index) {
#if FOCUSED_SAMPLER_CORE
    return focused_sampler_native[index];
#else
    return PL.samp[FOCUSED_SAMPLER_CELL];
#endif
}

void focused_sampler_arm(const dpool_t *pool) {
    focused_sampler_pool = pool;
    if (pool) focused_sampler_count = 0;
}

const FocusedSamplerIssue *focused_sampler_issues(unsigned *count) {
    *count = focused_sampler_count;
    return focused_sampler_records;
}

static void focused_sampler_set_rotate(int index) {
    if (index < 0 || index >= VK_POOL_SETS) return;
    ++focused_sampler_life[index];
    focused_sampler_previous[index] = PL.set_fence[index];
    focused_sampler_recycle_completed[index] = vk_sync_fence_done();
}

static void focused_sampler_set_bind(const VkExec *ex, int index, VkDescriptorSet set) {
    if (!focused_sampler_pool || focused_sampler_origin(ex->samp_pool) != focused_sampler_pool ||
        index < 0 || index >= VK_POOL_SETS) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    focused_sampler_pending = (FocusedSamplerIssue){
        .pool = focused_sampler_origin(ex->samp_pool), .set = set, .sampler = focused_sampler_handle(index),
        .scene = at.scene, .ordinal = at.ordinal, .fence = ex->fence, .handed = vk_sync_handed_final_fence(),
        .completed = vk_sync_fence_done(), .index = (unsigned)index, .generation = PL.completed_generation,
        .life = focused_sampler_life[index], .recycled_fence = focused_sampler_previous[index],
        .recycle_completed = focused_sampler_recycle_completed[index]};
}

static void focused_sampler_set_issued(const VkExec *ex) {
    const RcRegistryPosition at = vk_exec_resource_position();
    FocusedSamplerIssue use = focused_sampler_pending;
    if (!focused_sampler_pool || !use.set || use.pool != focused_sampler_origin(ex->samp_pool) || use.fence != ex->fence ||
        use.scene != at.scene || use.ordinal != at.ordinal) return;
    focused_sampler_pending = (FocusedSamplerIssue){0};
    if (focused_sampler_count == sizeof focused_sampler_records / sizeof *focused_sampler_records)
        rt_fatal("too many sampler probe issues");
    focused_sampler_records[focused_sampler_count++] = use;
    printf("sampler-native: issued scene=%llu ordinal=%llu fence=%llu original_pool=%p set=%p index=%u "
           "generation=%llu life=%llu native=%p handed=%llu completed=%llu recycled_fence=%llu recycle_completed=%llu\n",
           (unsigned long long)use.scene, (unsigned long long)use.ordinal, (unsigned long long)use.fence,
           (const void *)use.pool, (void *)use.set, use.index, (unsigned long long)use.generation,
           (unsigned long long)use.life, (void *)use.sampler, (unsigned long long)use.handed,
           (unsigned long long)use.completed, (unsigned long long)use.recycled_fence,
           (unsigned long long)use.recycle_completed);
}
