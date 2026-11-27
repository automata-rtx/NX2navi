from pathlib import Path
from difflib import unified_diff
stage=Path('build/private-bindless-bootstrap')
patch=[]

def edit(name, transform):
    path=Path(name); source=path.read_bytes(); before=source.decode().replace('\r\n','\n')
    after=transform(before)
    data=(after.replace('\n','\r\n') if b'\r\n' in source else after).encode()
    (stage/'edit'/name).write_bytes(data)
    patch.extend(unified_diff(source.decode().splitlines(True),data.decode().splitlines(True),'a/'+name,'b/'+name))

def replace(s, old, new, count=1):
    assert s.count(old)==count,(old,s.count(old),count)
    return s.replace(old,new)

def cases(pairs):
    def change(s):
        for old,new in pairs: s=replace(s,old,new)
        return s
    return change

edit('runtime/vk.h',cases([
    ('int vk_pool_marks_enabled(void);', '''void vk_pool_marks_decline(void);                    // optional resources refused before the first pool layout
int vk_pool_marks_enabled(void);'''),
]))
edit('runtime/vk_exec.h',cases([
    ('void vk_exec_draw_descriptor_shutdown(void);','''void vk_exec_draw_descriptor_shutdown(void);
void vk_exec_draw_bindless_shutdown(void); // After queue/recorder drain and pipeline layout destruction.'''),
]))
edit('runtime/vk_pipeline.c',cases([
    ('''static int marks_on = -1, marks_vs_ok, marks_fs_ok;

int vk_pool_marks_enabled(void) {''','''static int marks_on = -1, marks_vs_ok, marks_fs_ok;
static int marks_declined;

void vk_pool_marks_decline(void) { __atomic_store_n(&marks_declined, 1, __ATOMIC_RELEASE); }

int vk_pool_marks_enabled(void) {'''),
    ('''    return marks_on;
}

// A fragment shader that stores''','''    return marks_on && !__atomic_load_n(&marks_declined, __ATOMIC_ACQUIRE);
}

// A fragment shader that stores'''),
]))
edit('runtime/vk_backend.c',cases([
    ('''    vk_exec_draw_descriptor_shutdown();
    vk_exec_draw_fallback_shutdown();''','''    vk_exec_draw_descriptor_shutdown();
    vk_exec_draw_bindless_shutdown();
    vk_exec_draw_fallback_shutdown();'''),
]))

def draw(s):
    s=replace(s,'''static _Thread_local DrawDescriptorGrant *descriptor_binding_grant;
static void draw_descriptor_pools_complete(CbRes *);''','''static _Thread_local DrawDescriptorGrant *descriptor_binding_grant;
static void draw_descriptor_pools_complete(CbRes *);

// Vulkan does not report the bytes owned by a descriptor pool. Use the same bounded
// RAM/commit estimate for persistent bindless and command-buffer pools.
static uint64_t descriptor_pool_opaque_bytes(uint64_t descriptors) {
    return 128 * descriptors + (64u << 10);
}''')
    s=replace(s,'''sizeof(DrawDescriptorPool) + 128 * count + (64u << 10)''','''sizeof(DrawDescriptorPool) + descriptor_pool_opaque_bytes(count)''')
    s=replace(s,'''static void pool_marks_release(VkCtx *c);
static void pool_requirement_reset(void);''','''static void pool_requirement_reset(void);''')
    s=replace(s,'''    vk_exec_texture_publications_clear();
    player_mesh_shutdown();''','''    vk_exec_draw_bindless_shutdown();
    player_mesh_shutdown();''')
    s=replace(s,'''    if (vk_ctx()) mesh_ring_release(vk_ctx()), pool_marks_release(vk_ctx());   // made without the stand-ins below too''',
                  '''    if (vk_ctx()) mesh_ring_release(vk_ctx());''')
    s=replace(s,'''#define POOL_SETS VK_POOL_SETS
#define POOL_LOG (1u << 20)   // entries of the change log: binding * VK_POOL_TEX + id, one per write
static struct {
    VkDescriptorSetLayout layout, empty;
    VkDescriptorPool dpool;''','''#define POOL_SETS VK_POOL_SETS
#define POOL_LOG (1u << 20)   // entries of the change log: binding * VK_POOL_TEX + id, one per write
#define MARKS_RB 4

typedef struct {
    uint32_t log[POOL_LOG];
    uint64_t last[VK_POOL_KINDS * VK_POOL_TEX + VK_POOL_SAMP];
    uint64_t token[VK_POOL_TEX];
    VkImageView view[VK_POOL_KINDS * VK_POOL_TEX];
    VkImage image[VK_POOL_KINDS * VK_POOL_TEX];
    VkSampler sampler[VK_POOL_SAMP];
    PoolSlot slots[VK_POOL_TEX];
    uint8_t unres_on[VK_POOL_TEX], unres_in[VK_POOL_TEX];
    uint32_t entries[VK_POOL_TEX];
    int unres[VK_POOL_TEX]; // unres_in permits at most one queued entry for each slot
} PoolTables;

static struct {
    VkDescriptorSetLayout layout, empty;
    VkDescriptorPool dpool;
    RcBudgetTicket budget;
    PoolTables *tables;''')
    s=replace(s,'''int *unres, nunres, cunres;''','''int *unres, nunres;''')
    s=replace(s,'''const uint32_t *p; uint64_t fence; } rb[4];''','''const uint32_t *p; uint64_t fence; } rb[MARKS_RB];''')
    start=s.index('static void pool_marks_make(void);')
    end=s.index('// ---- pool marks (',start)
    s=s[:start]+'''static VkResult pool_marks_allocate(VkCtx *);
static void pool_marks_release(VkCtx *);
static void pool_marks_publish(VkCtx *);

static VkResult pool_create_layout(VkCtx *c, int marks, VkDescriptorSetLayout *layout) {
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceFeatures2(c->phys, &f2);   // create_device enables every supported feature
    PL.partially_bound = f12.descriptorBindingPartiallyBound;
    PL.uab = f12.descriptorBindingSampledImageUpdateAfterBind && f12.descriptorBindingPartiallyBound &&
             f12.descriptorBindingUpdateUnusedWhilePending;
    uint32_t nb = VK_POOL_KINDS + 1 + (marks ? 1u : 0u);
    VkDescriptorSetLayoutBinding b[VK_POOL_KINDS + 2];
    VkDescriptorBindingFlags fl[VK_POOL_KINDS + 2];
    VkDescriptorBindingFlags f = (PL.partially_bound ? VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT : 0) |
        (PL.uab ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT : 0);
    for (uint32_t k = 0; k <= VK_POOL_KINDS; k++) {
        b[k] = (VkDescriptorSetLayoutBinding){k, k < VK_POOL_KINDS ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER,
                                              k < VK_POOL_KINDS ? VK_POOL_TEX : VK_POOL_SAMP, VK_SHADER_STAGE_ALL, NULL};
        fl[k] = f;
    }
    if (marks) {
        b[VK_POOL_MARK_BINDING] = (VkDescriptorSetLayoutBinding){VK_POOL_MARK_BINDING, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                                                 VK_SHADER_STAGE_ALL, NULL};
        fl[VK_POOL_MARK_BINDING] = 0;
    }
    VkDescriptorSetLayoutBindingFlagsCreateInfo bf = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
                                                      .bindingCount = nb, .pBindingFlags = fl};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &bf,
                                          .flags = PL.uab ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT : 0,
                                          .bindingCount = nb, .pBindings = b};
    return vkCreateDescriptorSetLayout(c->device, &li, NULL, layout);
}

static VkResult pool_alloc_sets(VkCtx *c, VkDescriptorSetLayout layout, uint32_t n, int marks,
                                VkDescriptorPool *pool, VkDescriptorSet *sets) {
    VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_POOL_KINDS * VK_POOL_TEX * n},
                                  {VK_DESCRIPTOR_TYPE_SAMPLER, VK_POOL_SAMP * n}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, n}};
    VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                     .flags = PL.uab ? VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT : 0,
                                     .maxSets = n, .poolSizeCount = marks ? 3u : 2u, .pPoolSizes = ps};
    VkResult result = vkCreateDescriptorPool(c->device, &pi, NULL, pool);
    if (result != VK_SUCCESS) return result;
    VkDescriptorSetLayout ls[POOL_SETS];
    for (uint32_t i = 0; i < n; i++) ls[i] = layout;
    VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = *pool,
                                      .descriptorSetCount = n, .pSetLayouts = ls};
    result = vkAllocateDescriptorSets(c->device, &ai, sets);
    if (result != VK_SUCCESS) {
        vkDestroyDescriptorPool(c->device, *pool, NULL);
        *pool = VK_NULL_HANDLE;
    }
    return result;
}

static RcAdmissionVector pool_bootstrap_peak(uint32_t n, int marks) {
    const uint64_t descriptors = (uint64_t)n * (VK_POOL_KINDS * VK_POOL_TEX + VK_POOL_SAMP + marks);
    const uint64_t bytes = sizeof(PoolTables) + descriptor_pool_opaque_bytes(descriptors);
    return (RcAdmissionVector){.amount = {[RC_BUDGET_RAM] = bytes, [RC_BUDGET_COMMIT] = bytes}};
}

static void pool_publish_tables(PoolTables *tables) {
    PL.tables = tables;
    PL.log = tables->log;
    PL.last = tables->last;
    PL.tok = tables->token;
    PL.view = tables->view;
    PL.image = tables->image;
    PL.samp = tables->sampler;
    PL.ps = tables->slots;
    PL.unres_on = tables->unres_on;
    PL.unres_in = tables->unres_in;
    PL.unres = tables->unres;
    PL.ent = tables->entries;
}

static VkResult pool_layout_make(VkDescriptorSetLayout *out) {
    VkCtx *c = vk_ctx();
    int marks = vk_pool_marks_enabled(), marks_selected = !marks;
    VkResult result = VK_NOT_READY;
    // First charge the required ring, including its CPU tables. A smaller ring uses the same
    // actual completion/catch-up rules on devices with fewer admissible sets.
    for (uint32_t n = POOL_SETS; n; n--) {
        RcBudgetTicket ticket = {0};
        RcAdmissionVector peak = pool_bootstrap_peak(n, marks);
        if (resource_core_budget_reserve(RC_BUDGET_BUFFER, 1, &peak, &ticket) != RC_ADMISSION_OK) continue;
        if (!marks_selected) {
            VkResult marked = pool_marks_allocate(c);
            if (marked != VK_SUCCESS && marked != VK_ERROR_DEVICE_LOST) {
                marks = 0;
                vk_pool_marks_decline();
                rt_log("vk: bindless marks unavailable (%d), retain all reachable publications", (int)marked);
            } else if (marked == VK_ERROR_DEVICE_LOST) {
                if (resource_core_budget_cancel(&ticket) != RC_ADMISSION_OK)
                    rt_fatal("vk: bindless descriptor reservation lost on device loss");
                result = marked;
                break;
            }
            marks_selected = 1;
        }
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        result = pool_create_layout(c, marks, &layout);
        if (result != VK_SUCCESS) {
            if (resource_core_budget_cancel(&ticket) != RC_ADMISSION_OK)
                rt_fatal("vk: bindless descriptor layout reservation lost on rollback");
            break;
        }
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet sets[POOL_SETS] = {0};
        result = pool_alloc_sets(c, layout, n, marks, &pool, sets);
        if (result != VK_SUCCESS) {
            vkDestroyDescriptorSetLayout(c->device, layout, NULL);
            if (resource_core_budget_cancel(&ticket) != RC_ADMISSION_OK)
                rt_fatal("vk: bindless descriptor reservation lost on rollback");
            if (result == VK_ERROR_DEVICE_LOST) break;
            continue;
        }
        PoolTables *tables = calloc(1, sizeof *tables);
        if (!tables) {
            vkDestroyDescriptorPool(c->device, pool, NULL);
            vkDestroyDescriptorSetLayout(c->device, layout, NULL);
            if (resource_core_budget_cancel(&ticket) != RC_ADMISSION_OK)
                rt_fatal("vk: bindless host table reservation lost on rollback");
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
            break;
        }
        RcAdmissionVector actual = pool_bootstrap_peak(n, marks);
        if (!rc_admission_accounted(resource_core_budget_materialize(&ticket, &actual)))
            rt_fatal("vk: bindless ring allocation lost its budget owner");

        PL.budget = ticket;
        PL.dpool = pool;
        PL.nsets = (int)n;
        memcpy(PL.sets, sets, sizeof sets);
        PL.set = PL.sets[0];
        pool_publish_tables(tables);
        if (marks) pool_marks_publish(c);
        *out = layout;
        rt_log("vk: bindless texture pools: %d kinds x %d textures, %d samplers, %s, %d sets (one per submission in turn)%s",
               VK_POOL_KINDS, VK_POOL_TEX, VK_POOL_SAMP,
               PL.uab ? "update after bind" : "no update-after-bind on this GPU (entries written while bound are undefined)",
               PL.nsets, marks ? "; shaders mark the slots they sample (NX2NAVI_TEX_DISUSE)" : "");
        return VK_SUCCESS;
    }
    pool_marks_release(c);
    return result;
}

'''+s[end:]
    start=s.index('#define MARKS_EVERY 4')
    end=s.index('void vk_exec_pool_marks(VkExec *ex)',start)
    s=s[:start]+'''#define MARKS_EVERY 4

static void pool_marks_release(VkCtx *c) {
    __atomic_store_n(&PL.marks_ready, 0, __ATOMIC_RELEASE);
    for (int i = MARKS_RB - 1; i >= 0; --i) {
        if (PL.rb[i].alloc)
            resource_core_vma_destroy_buffer(c->vma, PL.rb[i].buf, PL.rb[i].alloc);
        memset(&PL.rb[i], 0, sizeof PL.rb[i]);
    }
    if (PL.marks_alloc) resource_core_vma_destroy_buffer(c->vma, PL.marks, PL.marks_alloc);
    PL.marks = VK_NULL_HANDLE;
    PL.marks_alloc = NULL;
}

static VkResult pool_marks_allocate(VkCtx *c) {
    const VkDeviceSize bytes = (VkDeviceSize)VK_POOL_TEX * sizeof(uint32_t);
    const VkBufferCreateInfo mark = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VkBufferCreateInfo readback = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo device = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};
    const VmaAllocationCreateInfo host = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
                 VMA_ALLOCATION_CREATE_MAPPED_BIT};
    RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 0};
    VmaAllocationCreateInfo mark_placement, readback_placement;
    RcAdmissionVector peak, one;
    VkResult result = resource_core_vma_buffer_peak(&request, &mark, &device, &mark_placement, &peak);
    if (result != VK_SUCCESS) return result;
    result = resource_core_vma_buffer_peak(&request, &readback, &host, &readback_placement, &one);
    if (result != VK_SUCCESS) return result;
    for (uint32_t d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++) {
        if (one.amount[d] > (UINT64_MAX - peak.amount[d]) / MARKS_RB) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        peak.amount[d] += MARKS_RB * one.amount[d];
    }
    RcBudgetTicket joint = {0};
    if (resource_core_budget_reserve(request.producer, request.required, &peak, &joint) != RC_ADMISSION_OK)
        return VK_NOT_READY;
    request.peak_ticket = &joint;
    result = resource_core_vma_create_buffer(&request, c->vma, &mark, &mark_placement, &PL.marks, &PL.marks_alloc, NULL, NULL);
    for (int i = 0; i < MARKS_RB && result == VK_SUCCESS; i++) {
        VmaAllocationInfo info;
        result = resource_core_vma_create_buffer(&request, c->vma, &readback, &readback_placement,
                                                  &PL.rb[i].buf, &PL.rb[i].alloc, &info, NULL);
        if (result == VK_SUCCESS && !info.pMappedData) result = VK_ERROR_MEMORY_MAP_FAILED;
        if (result == VK_SUCCESS) PL.rb[i].p = info.pMappedData;
    }
    if (resource_core_budget_cancel(&joint) != RC_ADMISSION_OK)
        rt_fatal("vk: bindless marks lost their joint reservation");
    if (result != VK_SUCCESS) pool_marks_release(c);
    return result;
}

static void pool_marks_publish(VkCtx *c) {
    VkDescriptorBufferInfo di = {PL.marks, 0, VK_WHOLE_SIZE};
    for (int i = 0; i < PL.nsets; i++) {
        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = PL.sets[i],
                                  .dstBinding = VK_POOL_MARK_BINDING, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &di};
        vkUpdateDescriptorSets(c->device, 1, &w, 0, NULL);
    }
    __atomic_store_n(&PL.marks_ready, 1, __ATOMIC_RELEASE);
}

'''+s[end:]
    s=replace(s,'''    if (!PL.layout) PL.layout = pool_layout_make();
    plat_mutex_unlock(&pool_lock_);
    return PL.layout;''','''    VkResult result = PL.layout ? VK_SUCCESS : pool_layout_make(&PL.layout);
    VkDescriptorSetLayout layout = PL.layout;
    plat_mutex_unlock(&pool_lock_);
    if (result != VK_SUCCESS) {
        vk_device_lost_check(result, "creating the required bindless descriptor ring");
        rt_fatal("vk: required bindless descriptor ring unavailable (%d)", (int)result);
    }
    return layout;''')
    s=replace(s,'''    if (PL.nunres == PL.cunres) {
        int n = PL.cunres ? PL.cunres * 2 : 1024;
        int *p = realloc(PL.unres, sizeof *p * (size_t)n);
        if (!p) rt_fatal("vk: out of memory");
        PL.unres = p, PL.cunres = n;
    }
    PL.unres[PL.nunres++] = (int)id;''','''    if (PL.nunres == VK_POOL_TEX) rt_fatal("vk: bindless unresolved slot ownership mismatch");
    PL.unres[PL.nunres++] = (int)id;''')
    s=replace(s,'''static uint32_t pool_nw;

static void pool_flush(void) {''','''static uint32_t pool_nw;

void vk_exec_draw_bindless_shutdown(void) {
    VkCtx *c = vk_ctx();
    if (!c || vk_device_is_lost()) return;
    vk_exec_texture_publications_clear();
    pool_nw = 0;
    if (PL.dpool) {
        if (resource_core_budget_retire(&PL.budget) != RC_ADMISSION_OK)
            rt_fatal("vk: bindless descriptor ring retirement lost its charge");
        vkDestroyDescriptorPool(c->device, PL.dpool, NULL);
    }
    pool_marks_release(c);
    if (PL.layout) vkDestroyDescriptorSetLayout(c->device, PL.layout, NULL);
    if (PL.empty) vkDestroyDescriptorSetLayout(c->device, PL.empty, NULL);
    free(PL.tables);
    if (PL.dpool && resource_core_budget_destroyed(&PL.budget) != RC_ADMISSION_OK)
        rt_fatal("vk: bindless descriptor ring destruction lost its charge");
    memset(&PL, 0, sizeof PL);
}

static void pool_flush(void) {''')
    return s

edit('runtime/vk_exec_draw.c',draw)
(stage/'bindless-bootstrap.patch').write_bytes(''.join(patch).encode())
