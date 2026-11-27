from pathlib import Path
from difflib import unified_diff
stage=Path('build/private-motion-present')
patch=[]

def edit(name, pairs):
    path=Path(name); original=path.read_bytes(); before=original.decode().replace('\r\n','\n')
    after=before
    for old,new in pairs:
        assert after.count(old)==1,(name,old,after.count(old))
        after=after.replace(old,new,1)
    data=(after.replace('\n','\r\n') if b'\r\n' in original else after).encode()
    (stage/'edit'/name).write_bytes(data)
    patch.extend(unified_diff(original.decode().splitlines(True),data.decode().splitlines(True),'a/'+name,'b/'+name))

edit('runtime/gfx_present.c',[
('''    if (p->image) vmaDestroyImage(c->vma, p->image, p->memory);
    p->view = VK_NULL_HANDLE;
    p->image = VK_NULL_HANDLE;
}

static int present_slot_image''','''    if (p->image) resource_core_vma_destroy_image(c->vma, p->image, p->memory);
    p->view = VK_NULL_HANDLE;
    p->image = VK_NULL_HANDLE;
    p->memory = NULL;
}

static int present_slot_image'''),
('''    present_slot_drop(p); // both consumers of this slot have retired
    VkCtx *c = vk_ctx();''','''    // The caller has confirmed both the graphics copy and the SDK retire condition. Keep this
    // generation available until the replacement image and view have both been prepared.
    VkCtx *c = vk_ctx();'''),
('''    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(c->vma, &ii, &ai, &p->image, &p->memory, NULL) != VK_SUCCESS) return 0;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = p->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = g_sc_fmt,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(c->device, &vi, NULL, &p->view) != VK_SUCCESS) { present_slot_drop(p); return 0; }
    p->extent = g_sc_ext;
    p->format = g_sc_fmt;''','''    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                                  .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};
    const RcVmaRequest request = {.producer = RC_BUDGET_OTHER, .required = 1};
    struct PresentSlot replacement = {0};
    VkResult result = resource_core_vma_create_image(&request, c->vma, &ii, &ai, &replacement.image,
                                                        &replacement.memory, NULL, NULL);
    if (result != VK_SUCCESS) {
        vk_device_lost_check(result, "admitting a DLSSG presentation slot");
        return 0;
    }
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = replacement.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = g_sc_fmt,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    result = vkCreateImageView(c->device, &vi, NULL, &view);
    if (result != VK_SUCCESS) {
        present_slot_drop(&replacement);
        vk_device_lost_check(result, "preparing a DLSSG presentation slot view");
        return 0;
    }
    present_slot_drop(p);
    p->image = replacement.image;
    p->memory = replacement.memory;
    p->view = view;
    p->extent = g_sc_ext;
    p->format = g_sc_fmt;'''),
])
edit('runtime/vk_dlaa.h',[
('''// Windows: releases the temporal size groups only.
void vk_dlaa_release(void);''','''// Windows: releases the temporal size and post groups; motion resources use the same idle proof on both platforms.
void vk_dlaa_release(void);
void vk_dlaa_motion_shutdown(void); // vk_device.c after successful device idle, before allocator teardown.'''),
])
edit('runtime/vk_device.c',[
('''        VkResult idle = vk_ctx() ? vk_device_wait_idle() : vkDeviceWaitIdle(g_vk.device);
        if (vk_gpa_on()) {''','''        VkResult idle = vk_ctx() ? vk_device_wait_idle() : vkDeviceWaitIdle(g_vk.device);
        if (idle == VK_SUCCESS) vk_dlaa_motion_shutdown();
        if (vk_gpa_on()) {'''),
])
edit('runtime/vk_dlaa.c',[
('''static int mv_init(void) {
    if (D.mv_ok >= 0) return D.mv_ok;
    D.mv_ok = 0;
    const VkCtx *c = vk_ctx();''','''static RcAdmissionVector mv_refused;
static int mv_waiting_capacity;

static void mv_discard(const VkCtx *c) {
    if (D.mv_pipe) vkDestroyPipeline(c->device, D.mv_pipe, NULL);
    if (D.mv_layout) vkDestroyPipelineLayout(c->device, D.mv_layout, NULL);
    if (D.mv_dsl) vkDestroyDescriptorSetLayout(c->device, D.mv_dsl, NULL);
    if (D.mv_samp) vkDestroySampler(c->device, D.mv_samp, NULL);
    if (D.camb) resource_core_vma_destroy_buffer(c->vma, D.camb, D.camb_mem);
    if (D.mvm) resource_core_vma_destroy_buffer(c->vma, D.mvm, D.mvm_mem);
    D.mv_pipe = VK_NULL_HANDLE;
    D.mv_layout = VK_NULL_HANDLE;
    D.mv_dsl = VK_NULL_HANDLE;
    D.mv_samp = VK_NULL_HANDLE;
    D.camb = D.mvm = VK_NULL_HANDLE;
    D.camb_mem = D.mvm_mem = NULL;
    D.mvm_map = NULL;
}

void vk_dlaa_motion_shutdown(void) {
    const VkCtx *c = vk_ctx();
    if (!c) return;
    mv_discard(c);
    mv_waiting_capacity = 0;
    D.mv_ok = -1;
}

static int mv_init(void) {
    if (D.mv_ok >= 0) return D.mv_ok;
    if (vk_sync_stopping() || vk_device_is_lost()) return 0;
    if (mv_waiting_capacity) {
        RcBudgetReadiness now;
        resource_core_budget_readiness(1, &now);
        if (!resource_core_budget_peak_ready(&mv_refused, &now)) return 0;
    }
    const VkCtx *c = vk_ctx();
    RcBudgetTicket joint = {0};
    RcAdmissionVector peak = {0};
    int peak_known = 0;'''),
('''    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &D.mv_dsl) != VK_SUCCESS) goto fail;
    VkBufferCreateInfo mbi''','''    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                                  .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};
    VkBufferCreateInfo mbi'''),
('''    VmaAllocationCreateInfo mai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                   .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                            VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo minfo;
    if (vmaCreateBuffer(c->vma, &mbi, &mai, &D.mvm, &D.mvm_mem, &minfo) != VK_SUCCESS) goto fail;
    D.mvm_map = minfo.pMappedData;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &D.mv_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(c->device, &li, NULL, &D.mv_layout) != VK_SUCCESS ||
        vkCreateSampler(c->device, &si, NULL, &D.mv_samp) != VK_SUCCESS ||
        vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS ||
        vmaCreateBuffer(c->vma, &bi, &ai, &D.camb, &D.camb_mem, NULL) != VK_SUCCESS)
        goto fail;''','''    VmaAllocationCreateInfo mai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                   .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT |
                                            VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                            VMA_ALLOCATION_CREATE_MAPPED_BIT};
    RcVmaRequest request = {.producer = RC_BUDGET_OTHER, .required = 1};
    VmaAllocationCreateInfo host, device;
    RcAdmissionVector dev_peak;
    VkResult r = resource_core_vma_buffer_peak(&request, &mbi, &mai, &host, &peak);
    if (r != VK_SUCCESS) goto fail;
    r = resource_core_vma_buffer_peak(&request, &bi, &ai, &device, &dev_peak);
    if (r != VK_SUCCESS) goto fail;
    for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++) {
        if (dev_peak.amount[d] > UINT64_MAX - peak.amount[d]) {
            r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
            goto fail;
        }
        peak.amount[d] += dev_peak.amount[d];
    }
    peak_known = 1;
    if (resource_core_budget_reserve(request.producer, request.required, &peak, &joint) != RC_ADMISSION_OK) {
        r = VK_NOT_READY;
        goto fail;
    }
    request.peak_ticket = &joint;
    VmaAllocationInfo minfo;
    r = resource_core_vma_create_buffer(&request, c->vma, &mbi, &host, &D.mvm, &D.mvm_mem, &minfo, NULL);
    if (r != VK_SUCCESS) goto fail;
    if (!minfo.pMappedData) {
        r = VK_ERROR_MEMORY_MAP_FAILED;
        goto fail;
    }
    D.mvm_map = minfo.pMappedData;
    r = resource_core_vma_create_buffer(&request, c->vma, &bi, &device, &D.camb, &D.camb_mem, NULL, NULL);
    if (r != VK_SUCCESS) goto fail;
    r = vkCreateDescriptorSetLayout(c->device, &dci, NULL, &D.mv_dsl);
    if (r != VK_SUCCESS) goto fail;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &D.mv_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    r = vkCreatePipelineLayout(c->device, &li, NULL, &D.mv_layout);
    if (r != VK_SUCCESS) goto fail;
    r = vkCreateSampler(c->device, &si, NULL, &D.mv_samp);
    if (r != VK_SUCCESS) goto fail;
    r = vkCreateShaderModule(c->device, &mi, NULL, &m);
    if (r != VK_SUCCESS) goto fail;'''),
('''    VkResult r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, NULL, &D.mv_pipe);
    vkDestroyShaderModule(c->device, m, NULL);
    m = VK_NULL_HANDLE;
    if (r != VK_SUCCESS) goto fail;
    return D.mv_ok = 1;
fail:
    if (m) vkDestroyShaderModule(c->device, m, NULL);   // made before a later step failed
    rt_log("dlaa: the motion-vector pass could not be set up: DLAA runs with zero motion");
    return 0;''','''    r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, NULL, &D.mv_pipe);
    vkDestroyShaderModule(c->device, m, NULL);
    if (r != VK_SUCCESS) goto fail;
    if (resource_core_budget_cancel(&joint) != RC_ADMISSION_OK)
        rt_fatal("dlaa: motion buffers lost their joint admission");
    mv_waiting_capacity = 0;
    return D.mv_ok = 1;
fail:
    mv_discard(c); // No command can use a motion provider before mv_ok becomes ready.
    if (joint.token.ledger && resource_core_budget_cancel(&joint) != RC_ADMISSION_OK)
        rt_fatal("dlaa: motion buffers lost their rollback reservation");
    vk_device_lost_check(r, "preparing the motion-vector pass");
    if (r == VK_NOT_READY) {
        if (!mv_waiting_capacity) rt_log("dlaa: motion-vector buffers await required admission");
        if (peak_known) {
            mv_refused = peak;
            mv_waiting_capacity = 1;
        }
    } else {
        mv_waiting_capacity = 0;
        D.mv_ok = 0;
        rt_log("dlaa: the motion-vector pass could not be set up (%d): DLAA runs with zero motion", (int)r);
    }
    return 0;'''),
('''    if (D.mv_pipe) vkDestroyPipeline(c->device, D.mv_pipe, NULL);
    if (D.mv_layout) vkDestroyPipelineLayout(c->device, D.mv_layout, NULL);
    if (D.mv_dsl) vkDestroyDescriptorSetLayout(c->device, D.mv_dsl, NULL);
    if (D.mv_samp) vkDestroySampler(c->device, D.mv_samp, NULL);
    if (D.camb) vmaDestroyBuffer(c->vma, D.camb, D.camb_mem);
    if (D.mvm) vmaDestroyBuffer(c->vma, D.mvm, D.mvm_mem);   // mapped for good: the destroy unmaps it
''',''),
])
(stage/'motion-present.patch').write_bytes(''.join(patch).encode())
