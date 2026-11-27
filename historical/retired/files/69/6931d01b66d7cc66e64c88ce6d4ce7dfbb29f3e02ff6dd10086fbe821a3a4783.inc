
struct VkMemNativeRmwWord {
    struct VkMemNativeRmwWord *next;
    SelectedMirrorWord source;
    VkMemSpan descriptor;
    VkMemSpanCapture *provider;
    RcBudgetTicket host;
    VkBuffer marker;
    VmaAllocation allocation;
    volatile uint32_t *mapped;
    RcRegistryWrite tickets[2];
    VkCommandBuffer body, bound;
    uint32_t references;
    RcRegistryPosition output;
    uint64_t marker_generation;
    int tail_recorded;
};

static struct {
    PFN_vkCmdPushDescriptorSetKHR push;
    VkDescriptorSetLayout set;
    VkPipelineLayout layout;
    VkPipeline pipeline;
    VkMemNativeRmwWord *scene;
    uint64_t generation;
    unsigned word_count;
} RW;

static void native_rmw_pipeline_destroy(VkCtx *c) {
    if (RW.pipeline) vkDestroyPipeline(c->device, RW.pipeline, NULL);
    if (RW.layout) vkDestroyPipelineLayout(c->device, RW.layout, NULL);
    if (RW.set) vkDestroyDescriptorSetLayout(c->device, RW.set, NULL);
    RW.pipeline = VK_NULL_HANDLE;
    RW.layout = VK_NULL_HANDLE;
    RW.set = VK_NULL_HANDLE;
}

static int native_rmw_pipeline_ready(VkCtx *c) {
    if (RW.pipeline) return 1;
    RW.push = (PFN_vkCmdPushDescriptorSetKHR)vk_dpa(c->device, "vkCmdPushDescriptorSetKHR");
    if (!RW.push) return 0;
    VkDescriptorSetLayoutBinding bindings[4];
    for (uint32_t i = 0; i < 4; ++i)
        bindings[i] = (VkDescriptorSetLayoutBinding){.binding = i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    const VkDescriptorSetLayoutCreateInfo set = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 4, .pBindings = bindings};
    const VkPushConstantRange constants = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 * sizeof(uint32_t)};
    const VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &RW.set, .pushConstantRangeCount = 1, .pPushConstantRanges = &constants};
    const VkShaderModuleCreateInfo module_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof native_rmw_word_spv, .pCode = native_rmw_word_spv};
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(c->device, &set, NULL, &RW.set) != VK_SUCCESS ||
        vkCreatePipelineLayout(c->device, &layout, NULL, &RW.layout) != VK_SUCCESS ||
        vkCreateShaderModule(c->device, &module_info, NULL, &module) != VK_SUCCESS) {
        native_rmw_pipeline_destroy(c);
        return 0;
    }
    const VkComputePipelineCreateInfo pipeline = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = module, .pName = "main"}, .layout = RW.layout};
    VkResult result = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &pipeline, NULL, &RW.pipeline);
    vkDestroyShaderModule(c->device, module, NULL);
    if (result != VK_SUCCESS) native_rmw_pipeline_destroy(c);
    return result == VK_SUCCESS;
}

static void native_rmw_word_destroy(VkMemNativeRmwWord *word) {
    if (word->marker) resource_core_vma_destroy_buffer(vk_ctx()->vma, word->marker, word->allocation);
    vk_mem_span_capture_release(&word->provider);
    RcBudgetTicket host = word->host;
    if (host.token.ledger && resource_core_budget_retire(&host) != RC_ADMISSION_OK)
        rt_fatal("vk: selected mesh word receipt lost its capacity charge");
    free(word);
    if (host.token.ledger && resource_core_budget_destroyed(&host) != RC_ADMISSION_OK)
        rt_fatal("vk: selected mesh word receipt lost its retired capacity charge");
}

static void native_rmw_word_release(void *opaque) {
    VkMemNativeRmwWord *word = opaque;
    if (__atomic_fetch_sub(&word->references, 1, __ATOMIC_ACQ_REL) == 1)
        native_rmw_word_destroy(word);
}

static void native_rmw_word_binding_canceled(void *opaque, int may_have_executed) {
    (void)may_have_executed;
    native_rmw_word_release(opaque);
}

int vk_mem_native_rmw_word_bind(VkMemNativeRmwWord *word, VkCommandBuffer body) {
    if (!word || !body || word->body || !word->tickets[0].id || !word->tickets[1].id) return 0;
    if (word->bound) return word->bound == body;
    word->bound = body;
    __atomic_fetch_add(&word->references, 1, __ATOMIC_RELAXED);
    // Binding can expose native memory before an actual draw. Keep the physical receipt in both cases.
    vk_completion_add_owned(word->source.read.scene, native_rmw_word_release, native_rmw_word_binding_canceled, word);
    return 1;
}

static RcSourceRange native_rmw_guest_range(const VkMemNativeRmwWord *word) {
    return (RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING, word->source.native.interval.address, 4};
}

static void native_rmw_word_cancel_tickets(VkMemNativeRmwWord *word, int possibly_executed) {
    RcRegistry *registry = rc_registry_runtime();
    for (unsigned i = 0; i < 2; ++i) {
        if (!word->tickets[i].id) continue;
        if (rc_registry_write_abandon(registry, word->tickets[i], possibly_executed) != RC_REGISTRY_OK)
            rc_registry_fail_closed(registry);
        word->tickets[i] = (RcRegistryWrite){0};
    }
}

void vk_mem_native_rmw_word_cancel(VkMemNativeRmwWord **owned) {
    if (!owned || !*owned) return;
    VkMemNativeRmwWord *word = *owned;
    *owned = NULL;
    native_rmw_word_cancel_tickets(word, 0);
    native_rmw_word_release(word);
}

static void native_rmw_word_cancel_submitted(void *opaque, int possibly_executed) {
    VkMemNativeRmwWord *word = opaque;
    native_rmw_word_cancel_tickets(word, possibly_executed);
    native_rmw_word_release(word);
}

static void native_rmw_word_completed(void *opaque) {
    VkMemNativeRmwWord *word = opaque;
    RcRegistry *registry = rc_registry_runtime();
    if (!word->tail_recorded || vmaInvalidateAllocation(vk_ctx()->vma, word->allocation, 0, 2 * sizeof(uint32_t)) != VK_SUCCESS ||
        word->mapped[0] > 1 || !rc_registry_position_handed(registry, word->output)) {
        native_rmw_word_cancel_submitted(word, 1);
        return;
    }
    const RcSourceRange written[2] = {word->source.native.interval.range, native_rmw_guest_range(word)};
    const int executed = word->mapped[0] == 1;
    const int visible = vk_mem_span_capture_current(word->provider, &word->descriptor);
    RcRegistryWriteCompletion completion[2] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        if (rc_registry_write_submit(registry, word->tickets[i], word->output.scene) != RC_REGISTRY_OK) {
            rc_registry_fail_closed(registry);
            native_rmw_word_cancel_submitted(word, 1);
            return;
        }
        completion[i] = (RcRegistryWriteCompletion){.ticket = word->tickets[i], .written = &written[i],
            .written_count = executed, .uncertain = &written[i], .uncertain_count = executed && !visible};
    }
    if (rc_registry_write_complete_extents(registry, completion, 2) != RC_REGISTRY_OK) {
        rc_registry_fail_closed(registry);
        native_rmw_word_cancel_submitted(word, 1);
        return;
    }
    if (executed && visible)
        vk_mem_buffer_write_completed(word->descriptor.pool, word->source.mirror,
            word->source.native.interval.address, 4, 1);
    native_rmw_word_release(word);
}

VkResult vk_mem_native_rmw_word_prepare(VkMemSpanCapture *provider, const VkMemSpan *descriptor,
    uint64_t descriptor_size, uint64_t word_address, RcRegistryPosition read,
    RcVmaDependency *dependency, VkMemNativeRmwWord **out) {
    if (!out || *out || vk_device_is_lost() || vk_sync_stopping()) return VK_ERROR_INITIALIZATION_FAILED;
    SelectedMirrorWord source;
    RcRegistryResult selected = selected_mirror_word(provider, descriptor, word_address, descriptor_size, read, &source);
    if (selected == RC_REGISTRY_OK)
        selected = rc_registry_buffer_access_check(rc_registry_runtime(), source.native, read);
    if (selected != RC_REGISTRY_OK) return VK_ERROR_FEATURE_NOT_PRESENT;
    VkCtx *c = vk_ctx();
    if (!native_rmw_pipeline_ready(c)) return VK_ERROR_FEATURE_NOT_PRESENT;

    RcBudgetTicket host = {0};
    const VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 2 * sizeof(uint32_t),
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    const VmaAllocationCreateInfo placement = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    const RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 1, .dependency = dependency,
        .host_bytes = sizeof(VkMemNativeRmwWord), .host_ticket = &host};
    VkBuffer marker = VK_NULL_HANDLE;
    VmaAllocation allocation = NULL;
    VmaAllocationInfo info;
    RcAdmissionStatus admitted = RC_ADMISSION_OK;
    VkResult result = resource_core_vma_create_buffer(&request, c->vma, &buffer, &placement,
        &marker, &allocation, &info, &admitted);
    if (result != VK_SUCCESS)
        return (admitted == RC_ADMISSION_REFUSED || admitted == RC_ADMISSION_NO_RECORDS) && dependency &&
            dependency->selected ? VK_NOT_READY : result;
    VkMemNativeRmwWord *word = info.pMappedData ? calloc(1, sizeof *word) : NULL;
    uint32_t *mapped = info.pMappedData;
    if (word) {
        mapped[0] = mapped[1] = 0;
        result = vmaFlushAllocation(c->vma, allocation, 0, 2 * sizeof *mapped);
    } else result = VK_ERROR_OUT_OF_HOST_MEMORY;
    const RcAdmissionVector retained = {.amount = {
        [RC_BUDGET_RAM] = sizeof *word, [RC_BUDGET_COMMIT] = sizeof *word}};
    if (result != VK_SUCCESS || !rc_admission_accounted(resource_core_budget_materialize(&host, &retained))) {
        resource_core_vma_destroy_buffer(c->vma, marker, allocation);
        resource_core_budget_cancel(&host);
        free(word);
        return result != VK_SUCCESS ? result : VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const uint64_t generation = ++RW.generation;
    if (!generation) rt_fatal("vk: native mesh RMW marker generation exhausted");
    *word = (VkMemNativeRmwWord){.source = source, .descriptor = *descriptor, .host = host, .marker = marker,
        .allocation = allocation, .mapped = mapped, .provider = vk_mem_span_capture_retain(provider),
        .marker_generation = generation, .references = 1};
    *out = word;
    return VK_SUCCESS;
}

int vk_mem_native_rmw_word_current(const VkMemNativeRmwWord *word, const VkMemSpan *descriptor,
                                  uint64_t word_address, RcRegistryPosition read) {
    if (!word || word->body || !word->marker || !word->marker_generation || !descriptor || vk_exec_shared() ||
        rc_registry_position_compare(word->source.read, read) ||
        rc_registry_position_compare(vk_exec_resource_position(), read)) return 0;
    SelectedMirrorWord now = {0};
    plat_mutex_lock_shared(&pool_lock);
    RcRegistryResult result = selected_mirror_word_locked(word->provider, descriptor, word_address,
        word->source.descriptor_size, read, &now);
    plat_mutex_unlock_shared(&pool_lock);
    const RcRegistryBufferSpan a = word->source.native, b = now.native;
    return result == RC_REGISTRY_OK && word->source.mirror == now.mirror && word->source.import == now.import &&
        a.interval.address == b.interval.address && a.interval.mapping == b.interval.mapping &&
        rc_range_equal(a.interval.range, b.interval.range) && a.native.allocation == b.native.allocation &&
        a.native.incarnation == b.native.incarnation && a.native.offset == b.native.offset &&
        rc_registry_buffer_access_check(rc_registry_runtime(), now.native, read) == RC_REGISTRY_OK;
}

VkDescriptorBufferInfo vk_mem_native_rmw_word_marker(const VkMemNativeRmwWord *word) {
    return word && !word->body ? (VkDescriptorBufferInfo){word->marker, 0, sizeof(uint32_t)} : (VkDescriptorBufferInfo){0};
}

RcRegistryResult vk_mem_native_rmw_word_declare(VkMemNativeRmwWord *word, RcRegistryPosition output) {
    if (!word || word->body || word->tickets[0].id || word->tickets[1].id ||
        output.scene != word->source.read.scene || !(output.ordinal & 1) ||
        output.ordinal - 1 != word->source.read.ordinal) return RC_REGISTRY_INVALID;
    RcRegistry *registry = rc_registry_runtime();
    RcRegistryResult result = rc_registry_write_begin_at(registry, word->source.native.interval.range,
        RC_REGISTRY_BUFFER, output, &word->tickets[0]);
    if (result == RC_REGISTRY_OK)
        result = rc_registry_write_begin_at(registry, native_rmw_guest_range(word), RC_REGISTRY_BUFFER, output, &word->tickets[1]);
    if (result != RC_REGISTRY_OK) native_rmw_word_cancel_tickets(word, 0);
    else word->output = output;
    return result;
}

void vk_mem_native_rmw_word_issued(VkMemNativeRmwWord **owned, VkCommandBuffer body) {
    VkMemNativeRmwWord *word = *owned;
    if (!word || !body || word->bound != body || word->body || !word->tickets[0].id || !word->tickets[1].id)
        rt_fatal("vk: issued native mesh RMW lost its exact receipt");
    *owned = NULL;
    word->body = body;
    word->next = RW.scene;
    RW.scene = word;
    RW.word_count++;
    if (rc_registry_buffer_access_record(rc_registry_runtime(), word->tickets[0], word->source.native, word->output) != RC_REGISTRY_OK)
        rc_registry_fail_closed(rc_registry_runtime());
    vk_completion_add_owned(word->output.scene, native_rmw_word_completed, native_rmw_word_cancel_submitted, word);
}

