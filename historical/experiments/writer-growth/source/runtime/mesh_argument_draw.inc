static int mesh_page_available(void *unused) {
    (void)unused;
    int found = 0;
    plat_mutex_lock(&spare_lock);
    for (int i = 0; i < nspare_chunk && !found; ++i) found = !spare_chunk[i].map;
    plat_mutex_unlock(&spare_lock);
    return found;
}

static VkResult mesh_page_new(Chunk *out, RcVmaDependency *dependency) {
    if (scratch_spare_take(out, 0)) return VK_SUCCESS;
    VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = MESH_ARGUMENT_PAGE_BYTES,
        .usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo allocation = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    RcVmaRequest request = {.producer = RC_BUDGET_BUFFER, .required = 1, .dependency = dependency};
    *out = (Chunk){.size = info.size};
    return resource_core_vma_create_buffer(&request, vk_ctx()->vma, &info, &allocation, &out->buf, &out->alloc,
                                          NULL, NULL);
}

static int mesh_page_take(VkExec *ex, int required, MeshArgument *out) {
    static PlatOnce once = PLAT_ONCE_INIT;
    plat_once(&once, scratch_register, NULL);
    CbRes *res = cb_res(ex);
    VkDeviceSize size = MESH_ARGUMENT_BYTES;
    Chunk *current = res->nmesh_pages ? &res->mesh_pages[res->nmesh_pages - 1] : NULL;
    if (!current || size > current->size - current->used) {
        if (!required) return 0; // Speculation never grows the allocation or requests progress.
        RcVmaDependency dependency = {0};
        Chunk fresh;
        VkResult result = mesh_page_new(&fresh, &dependency);
        if (result == VK_NOT_READY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY) {
            uint64_t prior = scratch_prior(ex->fence, MESH_ARGUMENT_PAGE_BYTES, 0, &dependency);
            if (!vk_exec_in_chunk() && (vk_regular_buffer_progress(&dependency, ex->fence, prior, mesh_page_available, NULL) ||
                (res->nmesh_pages && vk_exec_descriptor_prefix(ex, vk_exec_resource_position(), &prior)))) {
                result = mesh_page_new(&fresh, NULL);
                res = cb_res(ex);
            }
        }
        if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "admitting native indirect mesh arguments");
        if (result != VK_SUCCESS) return 0;
        if (res->nmesh_pages == res->cmesh_pages)
            res->mesh_pages = grow(res->mesh_pages, &res->cmesh_pages, sizeof *res->mesh_pages);
        current = &res->mesh_pages[res->nmesh_pages++];
        *current = fresh;
        scratch_attach(current, ex->fence);
    }
    *out = (MeshArgument){current->use, current->used};
    current->used += size;
    return 1;
}

static uint64_t mesh_argument_copy(VkExec *ex, const VkRegularDeviceRead *input, const VkMemSpan *selected,
                                   MeshArgument argument) {
    vk_gpu_gap_note(VK_GAP_MESH_RING, MESH_ARGUMENT_BYTES);
    vkCmdFillBuffer(ex->cb, argument.page->buffer, argument.offset + 4, 8, 1);
    VkBufferCopy copy = {input->descriptor.offset, argument.offset, sizeof(uint32_t)};
    vkCmdCopyBuffer(ex->cb, input->descriptor.buffer, argument.page->buffer, 1, &copy);
    mesh_count_note(ex, selected);
    ex->recorded += 2;
    const uint64_t part = vk_regular_buffer_execute_use(input->owner, input->storage_kind, input->descriptor.buffer);
    if (!part || vk_regular_buffer_execute_use(argument.page, REGULAR_STORAGE_SCRATCH, argument.page->buffer) != part)
        rt_fatal("vk: indirect mesh copy lost its physical part");
    return part;
}

static void mesh_argument_barrier(VkExec *ex) {
    VkMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, .dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT};
    VkDependencyInfo info = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
    vkCmdPipelineBarrier2(ex->cb, &info);
    ex->recorded++;
}

static int mesh_argument_can_prefetch(const VkRegularDeviceRead *input) {
    return input->ordered_result && input->interval.mapping && input->storage_kind != REGULAR_STORAGE_NATIVE_IMPORT;
}

static int mesh_ahead_take(VkExec *ex, const p_draw_mesh_ind *packet, MeshArgumentRead *read) {
    MeshAheadPlan *plan = &ex->dc->mesh_ahead_plan;
    if (plan->next == plan->count) return 0;
    if (plan->replay_break != vk_exec_brk_now() || plan->recorder != ex->dc->prep_incarnation ||
        plan->slots[plan->next].packet != packet) {
        plan->next = plan->count;
        return 0;
    }
    plan->valid = vk_native_effect_buffer_window(plan->inspected, read->input.at, plan->topology,
                                                plan->ranges, plan->valid);
    plan->inspected = read->input.at;
    unsigned i = plan->next++;
    const uint64_t bit = UINT64_C(1) << i;
    const MeshAheadArgument *old = &plan->slots[i];
    const VkRegularDeviceRead *now = &read->input;
    const int usable = (plan->valid & bit) && mesh_argument_can_prefetch(now) &&
        old->allocation == now->allocation && old->incarnation == now->incarnation &&
        old->mapping == now->interval.mapping && old->origin_generation == now->source_generation &&
        old->source_offset == now->descriptor.offset && rc_range_equal(plan->ranges[i], now->interval.range);
    plan->valid &= ~bit;
    if (!usable) return 0;
    read->argument = old->argument;
    read->ahead = 1;
    read->copied_part = vk_regular_buffer_execute_use(read->argument.page, REGULAR_STORAGE_SCRATCH,
                                                      read->argument.page->buffer);
    if (!read->copied_part) rt_fatal("vk: selected prefetched mesh argument lost its physical part");
    return 1;
}

static void mesh_arguments_prefetch(VkExec *ex, const p_draw_mesh_ind *packet, const MeshArgumentRead *read) {
    MeshAheadPlan *plan = &ex->dc->mesh_ahead_plan;
    if (plan->valid && plan->next < plan->count && plan->recorder == ex->dc->prep_incarnation) return;
    plan->next = plan->count = 0;
    plan->valid = 0;
    if (!mesh_ahead_on() || !mesh_argument_can_prefetch(&read->input) || vk_gpu_passes_capturing()) return;
    plan->inspected = read->input.at;
    plan->replay_break = vk_exec_brk_now();
    plan->recorder = ex->dc->prep_incarnation;
    plan->topology = vk_native_effect_topology();
    const void *run[MESH_PREFETCH_LIMIT];
    int n = vk_exec_mesh_run(packet, run, MESH_PREFETCH_LIMIT);
    for (int i = 0; i < n; ++i) {
        const p_draw_mesh_ind *future = run[i];
        VkMemSpan span;
        if (!vk_mem_lookup(future->ind, sizeof(uint32_t), &span) || span.offset % 4) break;
        // Avoid creating or syncing a future mirror. The same already bound pool has the same affine buffer.
        if (read->input.storage_kind == REGULAR_STORAGE_NATIVE_MIRROR && span.pool == read->input.owner)
            span.buffer = read->input.descriptor.buffer;
        VkRegularDeviceRead input;
        if (!regular_device_prepare_input(future->ind, sizeof(uint32_t), &span, plan->inspected, &input)) break;
        MeshArgument argument;
        int usable = mesh_argument_can_prefetch(&input) && mesh_page_take(ex, 0, &argument);
        if (usable) {
            mesh_argument_copy(ex, &input, &span, argument);
            plan->ranges[i] = input.interval.range;
            plan->slots[i] = (MeshAheadArgument){future, argument, input.allocation, input.incarnation,
                input.interval.mapping, input.source_generation, input.descriptor.offset};
            plan->valid |= UINT64_C(1) << i;
            plan->count++;
        }
        vk_regular_device_owner_release(input.owner, input.storage_kind);
        if (!usable) break;
    }
}

static void mesh_argument_drop(MeshArgumentRead *read) {
    if (!read) return;
    vk_regular_device_owner_release(read->input.owner, read->input.storage_kind);
    scratch_release(read->argument.page);
    free(read);
}

static MeshArgumentRead *mesh_argument_original(VkExec *ex, const p_draw_mesh_ind *packet) {
    EffectDeclaration *effect = effect_current;
    const RcRegistryPosition at = vk_exec_resource_position();
    if (!effect || effect->opcode != OP_DRAW_MESH_IND || !rc_registry_position_valid(at) ||
        effect->position.scene != at.scene || effect->position.ordinal != at.ordinal + 1) return NULL;
    if (effect->mesh_argument) return effect->mesh_argument;
    VkMemSpan span;
    if (!vk_mem_resolve(packet->ind, sizeof(uint32_t), &span) || span.offset % 4) return NULL;
    VK_MEM_USE(span);
    VkRegularDeviceRead input;
    if (!regular_device_prepare_input(packet->ind, sizeof(uint32_t), &span, at, &input)) return NULL;
    MeshArgumentRead *read = malloc(sizeof *read);
    if (!read) rt_fatal("vk: allocating an original indirect mesh argument");
    *read = (MeshArgumentRead){.input = input, .selected = span};
    if (!mesh_ahead_take(ex, packet, read)) {
        if (!mesh_page_take(ex, 1, &read->argument)) {
            mesh_argument_drop(read);
            if (vk_device_is_lost()) return NULL;
            rt_fatal("vk: required native indirect mesh argument storage is unavailable");
        }
        vk_exec_barrier(ex);
        read->copied_part = mesh_argument_copy(ex, &input, &span, read->argument);
        mesh_arguments_prefetch(ex, packet, read);
        mesh_argument_barrier(ex);
    }
    vk_regular_buffer_storage_retain(read->argument.page, REGULAR_STORAGE_SCRATCH);
    effect->mesh_argument = read;
    return read;
}

static void mesh_argument_issued(VkExec *ex, MeshArgumentRead *read) {
    read->input.program = ex->prog ? ex->prog->serial : 0;
    const uint64_t part = vk_regular_buffer_execute_use(read->argument.page, REGULAR_STORAGE_SCRATCH,
                                                       read->argument.page->buffer);
    if (!part) rt_fatal("vk: issued indirect mesh argument lost its native page");
    regular_device_note_bound(&read->input, REGULAR_DEVICE_MESH_COUNT, 0, part);
    if (rt_trace & RT_TRACE_PERF) {
        static unsigned ahead, calls;
        if (read->ahead) __atomic_add_fetch(&ahead, 1, __ATOMIC_RELAXED);
        if (__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED) % 20000 == 0)
            rt_log("perf: original indirect mesh argument draws: %u ahead of %u issued",
                __atomic_load_n(&ahead, __ATOMIC_RELAXED), __atomic_load_n(&calls, __ATOMIC_RELAXED));
    }
    if (mesh_argument_trace(read->ahead))
        rt_log("resource-core mesh-argument issued world=%d program=%llu scene=%llu ordinal=%llu part=%llu copy_part=%llu mode=%s "
               "source=%p source_offset=%llu source_bytes=4 native=%p native_offset=%llu native_bytes=12 "
               "mapping=%llu allocation=%llu incarnation=%llu ordered=%d",
            frame_step_world_us() >= 0, (unsigned long long)read->input.program,
            (unsigned long long)read->input.at.scene, (unsigned long long)read->input.at.ordinal,
            (unsigned long long)part, (unsigned long long)read->copied_part, read->ahead ? "ahead" : "at-cut",
            (void *)read->input.descriptor.buffer, (unsigned long long)read->input.descriptor.offset,
            (void *)read->argument.page->buffer, (unsigned long long)read->argument.offset,
            (unsigned long long)read->input.interval.mapping, (unsigned long long)read->input.allocation,
            (unsigned long long)read->input.incarnation, read->input.ordered_result);
}
