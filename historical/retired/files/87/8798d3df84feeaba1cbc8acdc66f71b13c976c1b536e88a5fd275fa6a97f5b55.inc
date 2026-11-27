typedef struct {
    VkSamplerSetLease lease;
    NvnSamplerAuthored *authored;
    uint32_t compatibility_generation;
} SamplerPhysicalSet;
static SamplerPhysicalSet sampler_sets[POOL_SETS];
static uint64_t sampler_set_next;
static SamplerCompatibility *sampler_compatibility;

static void sampler_compatibility_release(SamplerCompatibility *samplers) {
    if (samplers && !--samplers->refs) free(samplers);
}

static SamplerSelection sampler_publication_capture(const VkExec *ex, const VkPipeInfo *info) {
    vk_texture_lock();
    SamplerSelection s = {.policy = vk_sampler_publication_policy_locked()};
    if (info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS)
        s.authored = nvn_sampler_publication_capture(ex->samp_pool);
    if (!s.authored) {
        uint32_t generation = vk_sampler_gen();
        if (!sampler_compatibility || sampler_compatibility->generation != generation) {
            SamplerCompatibility *fresh = calloc(1, sizeof *fresh);
            if (!fresh) rt_fatal("vk: out of memory for unnamed sampler publication");
            fresh->generation = generation;
            fresh->refs = 1;
            int n = vk_sampler_slot_count_locked();
            if (n > VK_POOL_SAMP) n = VK_POOL_SAMP;
            for (int i = 0; i < n; i++) fresh->cells[i] = vk_sampler_by_id_locked(i);
            sampler_compatibility_release(sampler_compatibility);
            sampler_compatibility = fresh;
        }
        s.compatibility = sampler_compatibility;
        s.compatibility->refs++;
    }
    vk_texture_unlock();
    return s;
}

static uint64_t sampler_issue_window[4];

static int sampler_publication_match(int index, const SamplerSelection *selection) {
    const SamplerPhysicalSet *s = &sampler_sets[index];
    return s->lease.generation && s->authored == selection->authored &&
           (selection->authored ? s->lease.policy == selection->policy.revision :
                                  s->compatibility_generation == selection->compatibility->generation);
}

static void sampler_publication_install(int index, SamplerSelection *selection) {
    SamplerPhysicalSet *s = &sampler_sets[index];
    if (!sampler_publication_match(index, selection)) {
        if (__atomic_load_n(&s->lease.users, __ATOMIC_ACQUIRE))
            rt_fatal("vk: rewrite of a retained sampler descriptor set");
        NvnSamplerAuthored *authored = selection->authored;
        static VkDescriptorImageInfo descriptors[VK_POOL_SAMP]; // serialized by pool_mt
        for (int i = 0; i < VK_POOL_SAMP; i++) {
            VkSampler v = authored ?
                ((uint32_t)i < authored->count ? vk_sampler_publication_cell_locked(&authored->cells[i], selection->policy) :
                                                VK_NULL_HANDLE) :
                selection->compatibility->cells[i];

            descriptors[i] = (VkDescriptorImageInfo){.sampler = v ? v : Z.samp};
        }
        VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = PL.sets[index], .dstBinding = VK_POOL_KINDS, .descriptorCount = VK_POOL_SAMP,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = descriptors};
        vkUpdateDescriptorSets(vk_ctx()->device, 1, &write, 0, NULL);
        focused_sampler_descriptor_written(index, descriptors[FOCUSED_SAMPLER_CELL].sampler);
        nvn_sampler_authored_release(s->authored);
        s->authored = authored;
        selection->authored = NULL; // the physical descriptor publication owns this reference
        s->compatibility_generation = selection->compatibility ? selection->compatibility->generation : 0;
        s->lease.pool_id = authored ? authored->incarnation : 0;
        s->lease.version = authored ? authored->revision : s->compatibility_generation;
        s->lease.policy = selection->policy.revision;
        if (!(s->lease.generation = ++sampler_set_next)) rt_fatal("vk: sampler set generation exhausted");
    }
}

static void sampler_publication_bind(int index, const VkPipeInfo *info, const VkExec *ex) {
    SamplerPhysicalSet *s = &sampler_sets[index];
    uint64_t part = vk_sampler_publication_use(PL.publication[index], &s->lease);
    ex->dc->sampler_issue = (SamplerIssued){0};
    if (s->authored && s->authored->populated && info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        ex->dc->sampler_issue = (SamplerIssued){ex, vk_exec_resource_position(), s->authored->original, PL.sets[index],
            s->lease.pool_id, s->lease.version, s->lease.policy, s->lease.generation, part,
            (uint32_t)index, s->authored->count, s->authored->populated};
    }
}

static void sampler_publication_issued(const VkExec *ex) {
    SamplerIssued d = ex->dc->sampler_issue;
    ex->dc->sampler_issue = (SamplerIssued){0};
    RcRegistryPosition p = vk_exec_resource_position();
    if (d.exec != ex || !p.scene || p.scene != d.position.scene || p.ordinal != d.position.ordinal || !d.part) return;
    sampler_pending_clear(ex->dc);
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    unsigned index = (unsigned)(frame & 3u);
    uint64_t window = frame / 120 + 1;
    static uint32_t traced;
    if (vk_sampler_publication_trace()) {
        if (__atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) >= 256) return;
    } else if (__atomic_exchange_n(&sampler_issue_window[index], window, __ATOMIC_RELAXED) == window) return;
    rt_log("resource-core sampler-pool issued pool=%p pool_id=%llu version=%llu policy=%llu n=%u populated=%u "
           "descriptor_set=2 binding=16 set=%p set_index=%u set_gen=%llu scene=%llu ordinal=%llu part=%llu frame=%llu",
           (const void *)d.original, (unsigned long long)d.pool_id, (unsigned long long)d.version,
           (unsigned long long)d.policy, d.count, d.populated, (void *)d.set, d.index,
           (unsigned long long)d.generation, (unsigned long long)p.scene, (unsigned long long)p.ordinal,
           (unsigned long long)d.part, (unsigned long long)frame);
}

static void sampler_publication_reset(int index) {
    SamplerPhysicalSet *s = &sampler_sets[index];
    nvn_sampler_authored_release(s->authored);
    memset(s, 0, sizeof *s);
}

static void sampler_publication_shutdown(void) {
    sampler_compatibility_release(sampler_compatibility);
    sampler_compatibility = NULL;
    for (int i = 0; i < POOL_SETS; i++) {
        if (__atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE)) continue;
        if (PL.overflow[i]) vkDestroyDescriptorPool(vk_ctx()->device, PL.overflow[i], NULL);
        PL.overflow[i] = VK_NULL_HANDLE;
        sampler_publication_reset(i);
    }
}

