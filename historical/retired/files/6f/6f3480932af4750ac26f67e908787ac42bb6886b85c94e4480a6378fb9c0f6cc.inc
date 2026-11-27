// The normal pool lock already protects the Vulkan ring. The issue context is recorder-local.
enum { OBS_SAMPLER_WINDOWS = 17, OBS_SAMPLER_PER_WINDOW = 2 };
typedef struct {
    uint64_t generation, life, old_fence, recycle_completed;
    uint32_t samplers, sealed;
} SamplerObservedSet;
static SamplerObservedSet sampler_observed_sets[POOL_SETS];
typedef struct {
    const VkExec *exec;
    const dpool_t *original;
    VkPipeline pipeline;
    VkDescriptorSet set;
    RcRegistryPosition read;
    SamplerPoolOriginObservation origin;
    SamplerObservedSet installed;
    uint64_t fence, set_fence, bind_completed, handed;
    SamplerPoolModuleObservation module;
    uint32_t index, window;
    int64_t world_us;
} SamplerObservedDraw;
static _Thread_local SamplerObservedDraw sampler_observed_draw;
static uint32_t sampler_observed_counts[OBS_SAMPLER_WINDOWS];

static void sampler_pool_observer_install(void) {
    if (!sampler_pool_observer_on()) return;
    SamplerObservedSet *set = &sampler_observed_sets[PL.cur];
    set->generation = PL.completed_generation;
    set->samplers = PL.sgen;
    set->sealed = PL.sealed;
}

static void sampler_pool_observer_rotate(int index) {
    focused_sampler_set_rotate(index);
    if (!sampler_pool_observer_on()) return;
    SamplerObservedSet *set = &sampler_observed_sets[index];
    set->life++;
    set->old_fence = PL.set_fence[index];
    set->recycle_completed = vk_sync_fence_done();
    set->sealed = 0;
}

static void sampler_pool_observer_prepare_draw(const VkExec *ex, const VkPipeInfo *info) {
    sampler_observed_draw.exec = NULL;
    if (!sampler_pool_observer_on() || info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS) return;
    int64_t world = frame_step_world_us();
    uint64_t window = world < 0 ? 0 : (uint64_t)world / 5000000 + 1;
    if (window >= OBS_SAMPLER_WINDOWS ||
        __atomic_load_n(&sampler_observed_counts[window], __ATOMIC_RELAXED) >= OBS_SAMPLER_PER_WINDOW) return;
    const RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read)) return;
    const VkPipeline pipeline = ex->dc->B.pipe[0];
    const SamplerPoolModuleObservation module = sampler_pool_observer_pipeline_module(pipeline);
    if (!module.stage) return;
    sampler_observed_draw = (SamplerObservedDraw){.exec = ex, .original = nvn_sampler_publication_original(ex->samp_pool),
        .pipeline = pipeline, .read = read, .fence = ex->fence, .module = module, .world_us = world,
        .window = (uint32_t)window};
}

static void sampler_pool_observer_bind(const VkExec *ex, int index, VkDescriptorSet set) {
    focused_sampler_set_bind(ex, index, set);
    SamplerObservedDraw *draw = &sampler_observed_draw;
    if (draw->exec != ex) return;
    draw->set = set;
    draw->index = (uint32_t)index;
    draw->installed = sampler_observed_sets[index];
    draw->set_fence = PL.set_fence[index];
    draw->bind_completed = vk_sync_fence_done();
    draw->handed = vk_sync_handed_final_fence();
    draw->origin = sampler_pool_observer_origin(draw->original);
}

static void sampler_pool_observer_issued(const VkExec *ex) {
    focused_sampler_set_issued(ex);
    SamplerObservedDraw *draw = &sampler_observed_draw;
    if (draw->exec != ex || !draw->set) return;
    draw->exec = NULL;
    if (rc_registry_position_compare(draw->read, vk_exec_resource_position()) || draw->fence != ex->fence ||
        draw->original != nvn_sampler_publication_original(ex->samp_pool) || draw->pipeline != ex->dc->B.pipe[0] || !draw->installed.generation) return;
    if (__atomic_fetch_add(&sampler_observed_counts[draw->window], 1, __ATOMIC_RELAXED) >= OBS_SAMPLER_PER_WINDOW)
        return;
    SamplerPoolOriginObservation origin = draw->origin;
    SamplerObservedSet set = draw->installed;
    char module_digest[65];
    int module_dumped = sampler_pool_observer_dump_module(&draw->module, module_digest);
    rt_log("resource-core sampler-pool observed world_us=%lld frame=%llu scene=%llu ordinal=%llu "
           "stage=%#x pipeline=%#llx module_sha256=%s module_bytes=%u module_dumped=%d "
           "original_pool=%#llx live_incarnation=%llu births=%u finalized=%u slots=%u "
           "pool_registrations=%llu global_registrations=%llu unknown_registrations=%llu pending_registrations=%u registry_full=%u "
           "set=%#llx set_index=%u set_generation=%llu sampler_generation=%u set_life=%llu sealed=%u "
           "set_fence=%llu handed=%llu completed=%llu recycled_fence=%llu recycle_completed=%llu runtime_indices=unknown",
           (long long)draw->world_us, (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED),
           (unsigned long long)draw->read.scene, (unsigned long long)draw->read.ordinal, (unsigned)draw->module.stage,
           (unsigned long long)(uintptr_t)draw->pipeline, module_digest, draw->module.bytes, module_dumped,
           (unsigned long long)(uintptr_t)draw->original,
           (unsigned long long)origin.incarnation, origin.births, origin.finalized, origin.declared_slots,
           (unsigned long long)origin.registrations, (unsigned long long)origin.global_registrations,
           (unsigned long long)origin.unknown_registrations, origin.pending, origin.overflow,
           (unsigned long long)(uintptr_t)draw->set, draw->index, (unsigned long long)set.generation,
           set.samplers, (unsigned long long)set.life, set.sealed, (unsigned long long)draw->set_fence,
           (unsigned long long)draw->handed, (unsigned long long)draw->bind_completed,
           (unsigned long long)set.old_fence, (unsigned long long)set.recycle_completed);
}
