// The named planner still selects the exact authored cut. This arena publishes already selected 2D
// views to stable slots. Immutable per-recording roots own pages, and pages own the selected slots.
enum {
    INDIRECT_FAMILIES = 3, INDIRECT_PAGE_SHIFT = 6, INDIRECT_PAGE_SIZE = 1 << INDIRECT_PAGE_SHIFT,
    INDIRECT_IMAGE_ROOTS = VK_POOL_TEX / INDIRECT_PAGE_SIZE, INDIRECT_SAMPLER_ROOTS = VK_POOL_SAMP / INDIRECT_PAGE_SIZE,
    INDIRECT_ROOT_WORDS = 2 * INDIRECT_IMAGE_ROOTS + INDIRECT_SAMPLER_ROOTS,
    INDIRECT_MARK_WORDS = 2 * VK_POOL_TEX, INDIRECT_PAGE_COUNT = 8192, INDIRECT_ROOT_COUNT = 96,
    INDIRECT_IMAGE_KINDS = (1u << 2) | (1u << 3), INDIRECT_REBASE_LIMIT = 16384
};

typedef struct {
    VkImage image;
    VkImageView view;
    VkTextureTableViewHold *hold;
    VkSampler sampler;
} IndirectSlotKey;
typedef struct {
    IndirectSlotKey key;
    uint32_t refs, index, next;
} IndirectSlot;
typedef struct {
    uint32_t refs, family, next;
} IndirectPage;
typedef struct {
    VkSamplerSetLease lease;
    VkTextureTableCut *cut;
    uint64_t image_cursor, image_lineage;
    uint32_t kinds;
    uint8_t marked;
} IndirectRoot;
enum { INDIRECT_SEED_VIEW = 1, INDIRECT_SEED_CAPACITY, INDIRECT_SEED_DEFAULTS };
typedef struct {
    uint64_t released, cursor, lineage, frame, pool, sampler, revision, policy;
    uint32_t kind, cell, kinds;
    uint8_t reason;
} IndirectSeedWait;
static struct {
    VkDescriptorSetLayout layout[2];
    VkDescriptorPool pool;
    VkDescriptorSet set[2];
    VkBuffer buffer;
    VmaAllocation allocation;
    uint8_t *mapped;
    VkDeviceSize root_stride, marks_stride, pages_at, marks_at;
    nvn_hmap slot_by_key[INDIRECT_FAMILIES];
    IndirectSlot *slots[INDIRECT_FAMILIES];
    IndirectPage page[INDIRECT_PAGE_COUNT];
    IndirectRoot root[INDIRECT_ROOT_COUNT];
    uint32_t free_slot[INDIRECT_FAMILIES], free_page, current, generations;
    uint32_t occupied[INDIRECT_FAMILIES], occupied_pages, occupied_roots;
    uint32_t rebase_entries[INDIRECT_REBASE_LIMIT];
    uint64_t writes, clones, pages_copied, admitted, refused, report_window;
    uint64_t refused_no_seed, refused_unready, refused_space, seeds, seed_cells, last_program;
    uint64_t rebased, rebase_records, rebase_slots, refused_journal, refused_full_plan;
    uint64_t spare_allocation_frame, spare_permits, spare_used, spare_refused;
    IndirectSeedWait seed_wait[2];
    uint64_t released_roots, seed_retries, seed_waiting;
    int state, defaults, sparse_seed_done;
} indirect_pool;
static PlatMutex indirect_init_lock = PLAT_MUTEX_INIT;

static int indirect_option(void) {
    static int option;
    int enabled = __atomic_load_n(&option, __ATOMIC_ACQUIRE);
    if (!enabled) {
        enabled = rt_knob("TEXTURE_INDIRECT", "1") == 1 ? 1 : -1;
        __atomic_store_n(&option, enabled, __ATOMIC_RELEASE);
    }
    return enabled > 0;
}

static uint32_t indirect_family_cells(uint32_t family) {
    return family == 2 ? VK_POOL_SAMP : VK_POOL_TEX;
}

static VkDeviceSize indirect_align(VkDeviceSize size) {
    VkDeviceSize alignment = vk_ctx()->props.limits.minStorageBufferOffsetAlignment;
    return (size + alignment - 1) / alignment * alignment;
}

static void indirect_storage_destroy(void) {
    VkCtx *ctx = vk_ctx();
    if (indirect_pool.pool) vkDestroyDescriptorPool(ctx->device, indirect_pool.pool, NULL);
    for (unsigned i = 0; i < 2; ++i)
        if (indirect_pool.layout[i]) vkDestroyDescriptorSetLayout(ctx->device, indirect_pool.layout[i], NULL);
    if (indirect_pool.buffer) resource_core_vma_destroy_buffer(ctx->vma, indirect_pool.buffer, indirect_pool.allocation);
    for (unsigned family = 0; family < INDIRECT_FAMILIES; ++family) {
        free(indirect_pool.slots[family]);
        if (indirect_pool.slot_by_key[family].klen) nvn_hm_clear(&indirect_pool.slot_by_key[family], NULL);
    }
    memset(&indirect_pool, 0, sizeof indirect_pool);
}

static int indirect_storage_make(void) {
    VkCtx *ctx = vk_ctx();
    VkPhysicalDeviceVulkan12Properties p12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceProperties2(ctx->phys, &properties);
    vkGetPhysicalDeviceFeatures2(ctx->phys, &features);
    const VkPhysicalDeviceLimits *limits = &properties.properties.limits;
    const uint32_t descriptor_images = 2 * VK_POOL_TEX;
    if (!f12.descriptorBindingSampledImageUpdateAfterBind || !f12.descriptorBindingUpdateUnusedWhilePending ||
        !f12.descriptorBindingPartiallyBound || !f12.shaderSampledImageArrayNonUniformIndexing ||
        limits->maxBoundDescriptorSets < 4 || limits->maxDescriptorSetStorageBuffersDynamic < 2 ||
        p12.maxPerStageDescriptorUpdateAfterBindSampledImages < descriptor_images ||
        p12.maxDescriptorSetUpdateAfterBindSampledImages < descriptor_images ||
        p12.maxPerStageDescriptorUpdateAfterBindSamplers < VK_POOL_SAMP ||
        p12.maxDescriptorSetUpdateAfterBindSamplers < VK_POOL_SAMP) return 0;
    const VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    const VkDescriptorSetLayoutBinding physical[] = {
        {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_POOL_TEX, stages, NULL},
        {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_POOL_TEX, stages, NULL},
        {VK_POOL_KINDS, VK_DESCRIPTOR_TYPE_SAMPLER, VK_POOL_SAMP, stages, NULL}
    };
    const VkDescriptorBindingFlags update = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    const VkDescriptorBindingFlags flag[] = {update, update, update};
    VkDescriptorSetLayoutBindingFlagsCreateInfo flags = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 3, .pBindingFlags = flag};
    const VkDescriptorType dynamic = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    const VkDescriptorSetLayoutBinding mapping[] = {
        {0, dynamic, 1, stages, NULL}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stages, NULL}, {2, dynamic, 1, stages, NULL}
    };
    VkDescriptorSetLayoutCreateInfo arena_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &flags, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = 3, .pBindings = physical};
    VkDescriptorSetLayoutCreateInfo map_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 3, .pBindings = mapping};
    if (vkCreateDescriptorSetLayout(ctx->device, &arena_info, NULL, &indirect_pool.layout[0]) != VK_SUCCESS ||
        vkCreateDescriptorSetLayout(ctx->device, &map_info, NULL, &indirect_pool.layout[1]) != VK_SUCCESS) return 0;
    const VkDescriptorPoolSize types[] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, descriptor_images}, {VK_DESCRIPTOR_TYPE_SAMPLER, VK_POOL_SAMP},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}, {dynamic, 2}
    };
    VkDescriptorPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = 2, .poolSizeCount = 4, .pPoolSizes = types};
    if (vkCreateDescriptorPool(ctx->device, &pool, NULL, &indirect_pool.pool) != VK_SUCCESS) return 0;
    VkDescriptorSetAllocateInfo sets = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = indirect_pool.pool, .descriptorSetCount = 2, .pSetLayouts = indirect_pool.layout};
    if (vkAllocateDescriptorSets(ctx->device, &sets, indirect_pool.set) != VK_SUCCESS) return 0;
    const VkDeviceSize roots = INDIRECT_ROOT_WORDS * sizeof(uint32_t);
    const VkDeviceSize marks = INDIRECT_MARK_WORDS * sizeof(uint32_t);
    const VkDeviceSize pages = INDIRECT_PAGE_COUNT * INDIRECT_PAGE_SIZE * sizeof(uint32_t);
    if (limits->maxStorageBufferRange < pages || limits->maxStorageBufferRange < marks) return 0;
    indirect_pool.root_stride = indirect_align(roots);
    indirect_pool.marks_stride = indirect_align(marks);
    indirect_pool.pages_at = INDIRECT_ROOT_COUNT * indirect_pool.root_stride;
    indirect_pool.marks_at = indirect_pool.pages_at + indirect_align(pages);
    const VkDeviceSize bytes = indirect_pool.marks_at + INDIRECT_ROOT_COUNT * indirect_pool.marks_stride;
    const RcVmaRequest request = {.producer = RC_BUDGET_OTHER};
    const VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    const VmaAllocationCreateInfo memory = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
        .requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
    VmaAllocationInfo info;
    if (resource_core_vma_create_buffer(&request, ctx->vma, &buffer, &memory,
            &indirect_pool.buffer, &indirect_pool.allocation, &info, NULL) != VK_SUCCESS || !info.pMappedData) return 0;
    indirect_pool.mapped = info.pMappedData;
    memset(indirect_pool.mapped, 0, (size_t)bytes);
    const VkDescriptorBufferInfo ranges[] = {
        {indirect_pool.buffer, 0, roots}, {indirect_pool.buffer, indirect_pool.pages_at, pages},
        {indirect_pool.buffer, indirect_pool.marks_at, marks}
    };
    VkWriteDescriptorSet write[3];
    for (uint32_t i = 0; i < 3; ++i)
        write[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = indirect_pool.set[1], .dstBinding = i, .descriptorCount = 1,
            .descriptorType = i == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : dynamic, .pBufferInfo = &ranges[i]};
    vkUpdateDescriptorSets(ctx->device, 3, write, 0, NULL);
    for (unsigned family = 0; family < INDIRECT_FAMILIES; ++family) {
        uint32_t limit = indirect_family_cells(family);
        IndirectSlot *slots = calloc(limit, sizeof *slots);
        if (!slots) return 0;
        indirect_pool.slots[family] = slots;
        nvn_hm_init(&indirect_pool.slot_by_key[family], sizeof(IndirectSlotKey));
        for (uint32_t slot = 1; slot + 1 < limit; ++slot) slots[slot].next = slot + 1;
        indirect_pool.free_slot[family] = 1;
    }
    for (uint32_t page = 1; page + 1 < INDIRECT_PAGE_COUNT; ++page) indirect_pool.page[page].next = page + 1;
    indirect_pool.free_page = 1;
    return 1;
}

int vk_pool_indirect_layouts(VkDescriptorSetLayout *heap, VkDescriptorSetLayout *mapping) {
    plat_mutex_lock(&indirect_init_lock);
    if (!indirect_pool.state) {
        if (indirect_option() && indirect_storage_make()) indirect_pool.state = 1;
        else { indirect_storage_destroy(); indirect_pool.state = -1; }
    }
    const int ready = indirect_pool.state > 0;
    if (ready) {
        *heap = indirect_pool.layout[0];
        *mapping = indirect_pool.layout[1];
    }
    plat_mutex_unlock(&indirect_init_lock);
    return ready;
}

static uint32_t *indirect_root_map(uint32_t root) {
    return (uint32_t *)(indirect_pool.mapped + indirect_pool.root_stride * (root - 1));
}

static uint32_t *indirect_root_marks(uint32_t root) {
    return (uint32_t *)(indirect_pool.mapped + indirect_pool.marks_at + indirect_pool.marks_stride * (root - 1));
}

static uint32_t *indirect_page_values(uint32_t page) {
    return (uint32_t *)(indirect_pool.mapped + indirect_pool.pages_at) + page * INDIRECT_PAGE_SIZE;
}

static void indirect_slot_write(uint32_t family, uint32_t index, const IndirectSlotKey *key) {
    const uint32_t bindings[] = {2, 3, VK_POOL_KINDS};
    VkDescriptorImageInfo info = {key->sampler, key->view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = indirect_pool.set[0], .dstBinding = bindings[family], .dstArrayElement = index,
        .descriptorType = family == 2 ? VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .descriptorCount = 1, .pImageInfo = &info};
    vkUpdateDescriptorSets(vk_ctx()->device, 1, &write, 0, NULL);
    indirect_pool.writes++;
}

static void indirect_slot_release(uint32_t family, uint32_t index) {
    if (!index) return;
    IndirectSlot *slot = &indirect_pool.slots[family][index];
    if (--slot->refs) return;
    nvn_hm_del(&indirect_pool.slot_by_key[family], &slot->key);
    vk_texture_table_view_hold_release_locked(slot->key.hold);
    *slot = (IndirectSlot){.next = indirect_pool.free_slot[family]};
    indirect_pool.free_slot[family] = index;
    indirect_pool.occupied[family]--;
}

static IndirectSlot *indirect_slot_get(uint32_t family, const IndirectSlotKey *key) {
    IndirectSlot *slot = nvn_hm_get(&indirect_pool.slot_by_key[family], key);
    if (slot) { slot->refs++; return slot; }
    uint32_t index = indirect_pool.free_slot[family];
    if (!index) return NULL;
    slot = &indirect_pool.slots[family][index];
    indirect_pool.free_slot[family] = slot->next;
    *slot = (IndirectSlot){.key = *key, .refs = 1, .index = index};
    vk_texture_table_view_hold_retain(slot->key.hold);
    nvn_hm_put(&indirect_pool.slot_by_key[family], &slot->key, slot);
    indirect_slot_write(family, index, key);
    indirect_pool.occupied[family]++;
    return slot;
}

static void indirect_page_release(uint32_t page) {
    if (!page) return;
    IndirectPage *owner = &indirect_pool.page[page];
    if (--owner->refs) return;
    const uint32_t *values = indirect_page_values(page);
    for (uint32_t i = 0; i < INDIRECT_PAGE_SIZE; ++i) indirect_slot_release(owner->family, values[i]);
    *owner = (IndirectPage){.next = indirect_pool.free_page};
    indirect_pool.free_page = page;
    indirect_pool.occupied_pages--;
}

static int indirect_patch(uint32_t root, uint32_t family, uint32_t logical, IndirectSlot *slot) {
    const uint32_t index = slot ? slot->index : 0;
    const uint32_t offset = logical % INDIRECT_PAGE_SIZE;
    uint32_t *position = indirect_root_map(root) + family * INDIRECT_IMAGE_ROOTS + logical / INDIRECT_PAGE_SIZE;
    uint32_t old_page = *position / INDIRECT_PAGE_SIZE;
    uint32_t old_index = indirect_page_values(old_page)[offset];
    if (old_index == index) { indirect_slot_release(family, index); return 1; }
    if (!old_page || indirect_pool.page[old_page].refs > 1) {
        uint32_t page = indirect_pool.free_page;
        if (!page) { indirect_slot_release(family, index); return 0; }
        indirect_pool.free_page = indirect_pool.page[page].next;
        indirect_pool.page[page] = (IndirectPage){.refs = 1, .family = family};
        uint32_t *values = indirect_page_values(page);
        memcpy(values, indirect_page_values(old_page), INDIRECT_PAGE_SIZE * sizeof *values);
        for (uint32_t i = 0; i < INDIRECT_PAGE_SIZE; ++i)
            if (values[i]) indirect_pool.slots[family][values[i]].refs++;
        indirect_page_release(old_page);
        *position = page * INDIRECT_PAGE_SIZE;
        old_page = page;
        indirect_pool.pages_copied++;
        indirect_pool.occupied_pages++;
    }
    indirect_page_values(old_page)[offset] = index;
    indirect_slot_release(family, old_index);
    return 1;
}

static void indirect_mark_harvest(uint32_t root) {
    IndirectRoot *r = &indirect_pool.root[root - 1];
    if (!r->marked || __atomic_load_n(&r->lease.users, __ATOMIC_ACQUIRE)) return;
    uint32_t *marks = indirect_root_marks(root);
    const uint32_t *map = indirect_root_map(root);
    for (uint32_t kinds = r->kinds; kinds; kinds &= kinds - 1) {
        const uint32_t family = (uint32_t)__builtin_ctz(kinds) - 2;
        const uint32_t *root_family = map + family * INDIRECT_IMAGE_ROOTS;
        uint32_t *mark_family = marks + family * VK_POOL_TEX;
        for (uint32_t logical = 0; logical < VK_POOL_TEX; ++logical) {
            if (!mark_family[logical]) continue;
            mark_family[logical] = 0;
            const uint32_t base = root_family[logical / INDIRECT_PAGE_SIZE];
            uint32_t index = indirect_page_values(base / INDIRECT_PAGE_SIZE)[logical % INDIRECT_PAGE_SIZE];
            const IndirectSlotKey *key = &indirect_pool.slots[family][index].key;
            vk_texture_table_apply_indirect_mark_locked(r->cut, logical, key->image, key->hold);
        }
    }
    r->marked = 0;
}

static void indirect_root_release(uint32_t root) {
    IndirectRoot *r = &indirect_pool.root[root - 1];
    indirect_mark_harvest(root);
    const uint32_t *map = indirect_root_map(root);
    for (uint32_t i = 0; i < INDIRECT_ROOT_WORDS; ++i) indirect_page_release(map[i] / INDIRECT_PAGE_SIZE);
    if (r->cut) {
        vk_texture_table_cut_release_locked(r->cut);
        indirect_pool.released_roots++;
    }
    *r = (IndirectRoot){0};
    indirect_pool.occupied_roots--;
}

static uint32_t indirect_root_pick(uint32_t source) {
    uint32_t root = 0;
    for (uint32_t i = 0; i < INDIRECT_ROOT_COUNT; ++i) {
        IndirectRoot *r = &indirect_pool.root[i];
        if (i + 1 == source || i + 1 == indirect_pool.current) continue;
        if (r->lease.generation && !__atomic_load_n(&r->lease.users, __ATOMIC_ACQUIRE))
            indirect_root_release(i + 1);
        if (!r->lease.generation) { root = i + 1; break; }
    }
    if (!root) return 0;
    return root;
}
static void indirect_root_materialize(uint32_t source, uint32_t root) {
    uint32_t *map = indirect_root_map(root);
    if (source) {
        memcpy(map, indirect_root_map(source), INDIRECT_ROOT_WORDS * sizeof *map);
        for (uint32_t i = 0; i < INDIRECT_ROOT_WORDS; ++i)
            if (map[i]) indirect_pool.page[map[i] / INDIRECT_PAGE_SIZE].refs++;
    } else memset(map, 0, INDIRECT_ROOT_WORDS * sizeof *map);
    IndirectRoot *r = &indirect_pool.root[root - 1];
    r->lease.generation = ++indirect_pool.generations;
    if (!r->lease.generation) rt_fatal("vk: indirect texture root generation exhausted");
    indirect_pool.occupied_roots++;
    indirect_pool.clones++;
}

static void indirect_clear_family(uint32_t root, uint32_t family) {
    uint32_t *map = indirect_root_map(root) + family * INDIRECT_IMAGE_ROOTS;
    const uint32_t count = indirect_family_cells(family) / INDIRECT_PAGE_SIZE;
    for (uint32_t i = 0; i < count; ++i) {
        indirect_page_release(map[i] / INDIRECT_PAGE_SIZE);
        map[i] = 0;
    }
}

static int indirect_view_matches(uint32_t root, uint32_t family, uint32_t logical, TextureTableView view) {
    const uint32_t *map = indirect_root_map(root) + family * INDIRECT_IMAGE_ROOTS;
    const uint32_t base = map[logical / INDIRECT_PAGE_SIZE];
    const uint32_t index = indirect_page_values(base / INDIRECT_PAGE_SIZE)[logical % INDIRECT_PAGE_SIZE];
    if (!view.image) return !index;
    if (!index) return 0;
    const IndirectSlotKey *key = &indirect_pool.slots[family][index].key;
    return key->image == view.image && key->view == view.view && key->hold == view.hold;
}

static int indirect_patch_visible(uint32_t root, uint32_t family, uint32_t logical,
                                  TextureTableView view, uint64_t upload_submitted) {
    if (indirect_view_matches(root, family, logical, view)) return 1;
    if (!view.image) return indirect_patch(root, family, logical, NULL);
    if (!view.view || !vk_texture_table_view_indirect_ready(view.hold, view.image, upload_submitted)) {
        indirect_pool.refused_unready++;
        return 0;
    }
    const IndirectSlotKey key = {.image = view.image, .view = view.view, .hold = view.hold};
    IndirectSlot *slot = indirect_slot_get(family, &key);
    return slot && indirect_patch(root, family, logical, slot);
}

static TextureTableView indirect_desired_view(uint32_t entry) {
    return (TextureTableView){PL.image[entry], PL.view[entry], named_table.holds[entry]};
}

static int indirect_seed_can_retry(IndirectSeedWait *wait, const TextureTableRefresh *plan,
                                   const SamplerSelection *selection, uint32_t kinds) {
    if (!wait->reason) return 1;
    if (wait->reason == INDIRECT_SEED_DEFAULTS)
        return named_table_default(2) && named_table_default(3) && Z.samp;
    if (wait->reason == INDIRECT_SEED_CAPACITY) {
        const NvnSamplerAuthored *samplers = selection->authored;
        if (wait->released != indirect_pool.released_roots ||
            wait->pool != vk_texture_table_cut_pool(plan->cut) || wait->kinds != kinds ||
            wait->sampler != samplers->incarnation || wait->revision != samplers->revision ||
            wait->policy != selection->policy.revision) return 1;
        if (wait->frame == plan->frame) return 0;
        if (wait->lineage != PL.unjournaled_images || wait->cursor > PL.logn ||
            PL.logn - wait->cursor > INDIRECT_REBASE_LIMIT || PL.logn - wait->cursor > POOL_LOG) return 1;
        // A physical replacement can reduce slot demand without reducing row count. Use only the
        // admitted families' journal, once per frame, and skip traffic that cannot affect the seed.
        for (uint64_t q = wait->cursor; q < PL.logn; ++q) {
            uint32_t entry = PL.log[q % POOL_LOG];
            uint32_t kind = entry / VK_POOL_TEX;
            if (kind >= 2 && kind <= 3 && (kinds & (1u << kind)) && PL.last[entry] == q + 1) return 1;
        }
        wait->cursor = PL.logn;
        wait->frame = plan->frame;
        return 0;
    }
    const uint32_t mask = 1u << wait->kind;
    if (!(kinds & mask)) return 1;
    // The named planner emits unresolved cells in ascending logical order. Read only the blocked
    // cell at today's cut, using the current overlay before any inherited installed value.
    uint32_t lo = 0, hi = plan->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (plan->cells[mid].id < wait->cell) lo = mid + 1;
        else hi = mid;
    }
    TextureTableView view = {0};
    if (lo < plan->count && plan->cells[lo].id == wait->cell) {
        if (plan->cells[lo].history_standins & mask) return 0;
        view = plan->cells[lo].views[wait->kind];
    } else if (!plan->full) {
        view = indirect_desired_view(wait->kind * VK_POOL_TEX + wait->cell);
    }
    if (!view.image) return 1;
    uint64_t submitted, completed;
    vk_upload_progress(&submitted, &completed);
    return view.view && vk_texture_table_view_indirect_ready(view.hold, view.image, submitted);
}

static void indirect_seed_wait_view(IndirectSeedWait *wait, uint32_t kind, uint32_t cell) {
    if (!wait) return;
    wait->reason = INDIRECT_SEED_VIEW;
    wait->kind = kind;
    wait->cell = cell;
}

static int indirect_seed_patch(IndirectSeedWait *wait, uint32_t root, uint32_t kind, uint32_t cell,
                               TextureTableView view, uint64_t submitted) {
    if (indirect_patch_visible(root, kind - 2, cell, view, submitted)) return 1;
    if (wait && view.image && (!view.view || !vk_texture_table_view_indirect_ready(view.hold, view.image, submitted)))
        indirect_seed_wait_view(wait, kind, cell);
    return 0;
}

static int indirect_history_complete(const IndirectRoot *root) {
    return root && root->image_lineage == PL.unjournaled_images && root->image_cursor <= PL.logn &&
        PL.logn - root->image_cursor <= POOL_LOG && PL.logn - root->image_cursor <= INDIRECT_REBASE_LIMIT;
}

// PL.last uses the same one-based positions as direct bank catch-up. Owner-only replacements are
// also journaled. A newer selected plan cell takes precedence over the installed desired projection.
static uint32_t indirect_rebase_entries(uint32_t current, uint32_t kinds, const uint64_t *overlay) {
    const IndirectRoot *previous = &indirect_pool.root[current - 1];
    uint32_t count = 0;
    indirect_pool.rebase_records += PL.logn - previous->image_cursor;
    for (uint64_t q = previous->image_cursor; q < PL.logn; ++q) {
        const uint32_t entry = PL.log[q % POOL_LOG];
        const uint32_t kind = entry / VK_POOL_TEX;
        if (kind < 2 || kind > 3 || !(kinds & (1u << kind)) || PL.last[entry] != q + 1) continue;
        const uint32_t id = entry % VK_POOL_TEX;
        if (overlay[id / 64] & (UINT64_C(1) << (id % 64))) continue;
        if (!indirect_view_matches(current, kind - 2, id, indirect_desired_view(entry)))
            indirect_pool.rebase_entries[count++] = entry;
    }
    return count;
}

static void indirect_pool_collect_locked(void) {
    for (uint32_t i = 0; i < INDIRECT_ROOT_COUNT; ++i) {
        IndirectRoot *r = &indirect_pool.root[i];
        if (!r->lease.generation || __atomic_load_n(&r->lease.users, __ATOMIC_ACQUIRE)) continue;
        if (indirect_pool.current == i + 1) indirect_mark_harvest(i + 1);
        else indirect_root_release(i + 1);
    }
}

static void indirect_pool_shutdown(void) {
    plat_mutex_lock(&indirect_init_lock);
    if (indirect_pool.state > 0) {
        vk_texture_lock();
        indirect_pool.current = 0;
        indirect_pool_collect_locked();
        const int leased = indirect_pool.occupied_roots != 0;
        vk_texture_unlock();
        if (!leased) indirect_storage_destroy();
    }
    plat_mutex_unlock(&indirect_init_lock);
}

// Check the same immutable current-root view and submitted-upload cutoff as the patch path.
// A precheck never supplies a result to the writer or transfers a view hold.
static int indirect_preflight_unready(uint32_t root, uint32_t family, uint32_t cell,
                                     TextureTableView view, uint64_t submitted) {
    return view.image && !indirect_view_matches(root, family, cell, view) &&
           (!view.view || !vk_texture_table_view_indirect_ready(view.hold, view.image, submitted));
}

static int indirect_preflight_refused(const TextureTableRefresh *plan, uint32_t current, uint32_t kinds,
                                      uint32_t rebase, uint64_t submitted) {
    for (uint32_t i = 0; i < rebase; ++i) {
        const uint32_t entry = indirect_pool.rebase_entries[i];
        if (indirect_preflight_unready(current, entry / VK_POOL_TEX - 2, entry % VK_POOL_TEX,
                                       indirect_desired_view(entry), submitted)) return 1;
    }
    for (uint32_t i = 0; i < plan->count; ++i) {
        const TextureTableCell *cell = &plan->cells[i];
        if (cell->history_standins & kinds) return 0;
        for (uint32_t pending = kinds; pending; pending &= pending - 1) {
            const uint32_t kind = (uint32_t)__builtin_ctz(pending);
            if (indirect_preflight_unready(current, kind - 2, cell->id, cell->views[kind], submitted)) return 1;
        }
    }
    return 0;
}

static int indirect_preflight_on(void) {
    static int enabled = -1;
    if (enabled < 0) enabled = rt_knob("INDIRECT_REFUSAL_PREFLIGHT", "0") == 1;
    return enabled;
}

static uint32_t indirect_prepare(const TextureTableRefresh *plan, const SamplerSelection *selection) {
    const uint32_t image_kinds = plan->kinds & INDIRECT_IMAGE_KINDS;
    if (!plan->cut || !image_kinds || !selection->authored || plan->replay) return 0;
    const NvnSamplerAuthored *samplers = selection->authored;
    uint32_t current = indirect_pool.current;
    IndirectRoot *previous = current ? &indirect_pool.root[current - 1] : NULL;
    const int same_samplers = previous && previous->lease.pool_id == samplers->incarnation &&
        previous->lease.version == samplers->revision && previous->lease.policy == selection->policy.revision;
    const int history = indirect_history_complete(previous);
    const int installed = named_table.installed &&
        vk_texture_table_cut_pool(named_table.cut) == vk_texture_table_cut_pool(plan->cut);
    const int sparse_seed = !plan->full && !previous && !indirect_pool.sparse_seed_done && installed;
    const int full_seed = plan->full && !history;
    if (plan->full && !full_seed) {
        // The direct install already calculates the physical changes of a full plan. Consume its
        // exact journal on the next sparse operation instead of walking the same projection twice.
        indirect_pool.refused_full_plan++;
        return 0;
    }
    IndirectSeedWait *seed = sparse_seed || full_seed ? &indirect_pool.seed_wait[full_seed] : NULL;
    if (seed) {
        if (!indirect_seed_can_retry(seed, plan, selection, image_kinds)) {
            indirect_pool.seed_waiting++;
            return 0;
        }
        indirect_pool.seed_retries += seed->reason != 0;
        *seed = (IndirectSeedWait){.reason = INDIRECT_SEED_CAPACITY, .released = indirect_pool.released_roots,
            .cursor = PL.logn, .lineage = PL.unjournaled_images, .frame = plan->frame,
            .pool = vk_texture_table_cut_pool(plan->cut), .kinds = image_kinds,
            .sampler = samplers->incarnation, .revision = samplers->revision, .policy = selection->policy.revision};
    }
    if (!plan->full && !sparse_seed && (!history || !installed)) {
        if (previous) indirect_pool.refused_journal++;
        else indirect_pool.refused_no_seed++;
        return 0;
    }
    uint64_t overlay[(VK_POOL_TEX + 63) / 64];
    uint32_t rebase = 0;
    if (sparse_seed || (history && previous->image_cursor != PL.logn)) {
        memset(overlay, 0, sizeof overlay);
        for (uint32_t i = 0; i < plan->count; ++i) {
            const uint32_t id = plan->cells[i].id;
            overlay[id / 64] |= UINT64_C(1) << (id % 64);
        }
        if (!sparse_seed) rebase = indirect_rebase_entries(current, image_kinds, overlay);
    }
    if (same_samplers && history && previous->cut == plan->cut && previous->kinds == image_kinds &&
        previous->image_cursor == PL.logn && !plan->changed) return current;
    const int preflight = !full_seed && !sparse_seed && previous->kinds == image_kinds &&
        indirect_preflight_on();
    uint32_t root = indirect_root_pick(current);
    if (!root) { indirect_pool.refused_space++; return 0; }
    if (!preflight) indirect_root_materialize(current, root);
    uint64_t submitted, completed;
    vk_upload_progress(&submitted, &completed);
    (void)completed;
    if (preflight) {
        if (indirect_preflight_refused(plan, current, image_kinds, rebase, submitted)) {
            indirect_pool.refused_unready++;
            return 0;
        }
        indirect_root_materialize(current, root);
    }
    if (full_seed || sparse_seed) {
        indirect_clear_family(root, 0);
        indirect_clear_family(root, 1);
    } else {
        for (uint32_t gone = previous->kinds & ~image_kinds; gone; gone &= gone - 1)
            indirect_clear_family(root, (uint32_t)__builtin_ctz(gone) - 2);
    }
    if (sparse_seed) {
        // Bootstrap from the retained installed projection. After success, journal succession
        // replaces this dense walk until a genuine loss needs an authoritative full plan.
        for (uint32_t kinds = image_kinds; kinds; kinds &= kinds - 1) {
            uint32_t kind = (uint32_t)__builtin_ctz(kinds);
            for (uint32_t id = 0; id < VK_POOL_TEX; ++id) {
                uint32_t entry = kind * VK_POOL_TEX + id;
                if (!PL.image[entry] || (overlay[id / 64] & (UINT64_C(1) << (id % 64)))) continue;
                const TextureTableView view = indirect_desired_view(entry);
                if (!indirect_seed_patch(seed, root, kind, id, view, submitted)) goto unavailable;
                indirect_pool.seed_cells++;
            }
        }
    }
    for (uint32_t i = 0; i < rebase; ++i) {
        const uint32_t entry = indirect_pool.rebase_entries[i];
        if (!indirect_patch_visible(root, entry / VK_POOL_TEX - 2, entry % VK_POOL_TEX,
                                    indirect_desired_view(entry), submitted)) goto unavailable;
    }
    for (uint32_t i = 0; i < plan->count; ++i) {
        const TextureTableCell *cell = &plan->cells[i];
        if (cell->history_standins & image_kinds) {
            indirect_seed_wait_view(seed, (uint32_t)__builtin_ctz(cell->history_standins & image_kinds), cell->id);
            goto unavailable;
        }
        for (uint32_t kinds = image_kinds; kinds; kinds &= kinds - 1) {
            uint32_t kind = (uint32_t)__builtin_ctz(kinds);
            if (!indirect_seed_patch(seed, root, kind, cell->id, cell->views[kind], submitted)) goto unavailable;
        }
    }
    if (!same_samplers) {
        indirect_clear_family(root, 2);
        for (uint32_t id = 0; id < samplers->count && id < VK_POOL_SAMP; ++id) {
            VkSampler sampler = vk_sampler_publication_cell_locked(&samplers->cells[id], selection->policy);
            if (!sampler || sampler == Z.samp) continue;
            const IndirectSlotKey key = {.sampler = sampler};
            IndirectSlot *slot = indirect_slot_get(2, &key);
            if (!slot || !indirect_patch(root, 2, id, slot)) goto unavailable;
        }
    }
    if (!indirect_pool.defaults) {
        const IndirectSlotKey image = {.view = named_table_default(2)};
        const IndirectSlotKey array = {.view = named_table_default(3)};
        const IndirectSlotKey sampler = {.sampler = Z.samp};
        if (!image.view || !array.view || !sampler.sampler) {
            if (seed) seed->reason = INDIRECT_SEED_DEFAULTS;
            goto unavailable;
        }
        indirect_slot_write(0, 0, &image);
        indirect_slot_write(1, 0, &array);
        indirect_slot_write(2, 0, &sampler);
        indirect_pool.defaults = 1;
    }
    IndirectRoot *r = &indirect_pool.root[root - 1];
    r->cut = plan->cut;
    r->kinds = image_kinds;
    vk_texture_table_cut_retain_locked(r->cut);
    r->lease.pool_id = samplers->incarnation;
    r->lease.version = samplers->revision;
    r->lease.policy = selection->policy.revision;
    indirect_pool.seeds += sparse_seed || full_seed;
    indirect_pool.rebased += rebase != 0;
    indirect_pool.rebase_slots += rebase;
    return root;
unavailable:
    indirect_root_release(root);
    return 0;
}

static void indirect_bind(VkExec *ex, const VkPipeInfo *info, uint32_t root) {
    IndirectRoot *r = &indirect_pool.root[root - 1];
    indirect_pool.current = root;
    indirect_pool.last_program = ex->prog->serial;
    r->image_cursor = PL.logn;
    r->image_lineage = PL.unjournaled_images;
    indirect_pool.sparse_seed_done = 1;
    memset(indirect_pool.seed_wait, 0, sizeof indirect_pool.seed_wait);
    uint64_t part = vk_sampler_publication_use(NULL, &r->lease, 1);
    if (!part) rt_fatal("vk: indirect texture map without a recorder part");
    const uint32_t offsets[] = {(uint32_t)(indirect_pool.root_stride * (root - 1)),
        (uint32_t)(indirect_pool.marks_stride * (root - 1))};
    vkCmdBindDescriptorSets(ex->cb, info->bind_point, info->layout, 2, 1, &indirect_pool.set[0], 0, NULL);
    vkCmdBindDescriptorSets(ex->cb, info->bind_point, info->layout, 3, 1, &indirect_pool.set[1], 2, offsets);
    r->marked = vk_pool_marks_enabled() != 0;
    indirect_pool.admitted++;
}

static void indirect_report(uint64_t frame) {
    uint64_t window = frame / 60;
    if (window == indirect_pool.report_window) return;
    indirect_pool.report_window = window;
    rt_log("resource-core texture-indirect frame=%llu cumulative_admitted=%llu cumulative_refused=%llu "
           "refused_seed=%llu refused_owner_upload=%llu refused_root_space=%llu descriptor_writes=%llu "
           "root_copies=%llu page_copies=%llu seeds=%llu seed_cells=%llu roots=%u pages=%u slots_2d=%u slots_array=%u slots_sampler=%u "
           "spare_permits=%llu spare_used=%llu spare_refused=%llu "
           "rebases=%llu journal_records=%llu journal_slots=%llu refused_journal=%llu refused_full_plan=%llu "
           "seed_waiting=%llu seed_retries=%llu",
        (unsigned long long)frame, (unsigned long long)indirect_pool.admitted,
        (unsigned long long)indirect_pool.refused, (unsigned long long)indirect_pool.refused_no_seed,
        (unsigned long long)indirect_pool.refused_unready, (unsigned long long)indirect_pool.refused_space,
        (unsigned long long)indirect_pool.writes, (unsigned long long)indirect_pool.clones,
        (unsigned long long)indirect_pool.pages_copied, (unsigned long long)indirect_pool.seeds,
        (unsigned long long)indirect_pool.seed_cells, indirect_pool.occupied_roots, indirect_pool.occupied_pages,
        indirect_pool.occupied[0], indirect_pool.occupied[1], indirect_pool.occupied[2],
        (unsigned long long)indirect_pool.spare_permits, (unsigned long long)indirect_pool.spare_used,
        (unsigned long long)indirect_pool.spare_refused, (unsigned long long)indirect_pool.rebased,
        (unsigned long long)indirect_pool.rebase_records, (unsigned long long)indirect_pool.rebase_slots,
        (unsigned long long)indirect_pool.refused_journal, (unsigned long long)indirect_pool.refused_full_plan,
        (unsigned long long)indirect_pool.seed_waiting, (unsigned long long)indirect_pool.seed_retries);
}
