static void pool_index_snapshot_release(void *arg) {
    PoolIndexSnapshot *snapshot = arg;
    if (!snapshot || __atomic_sub_fetch(&snapshot->refs, 1, __ATOMIC_ACQ_REL)) return;
    vk_staging_prepare_cancel(&snapshot->readback);
    resource_core_vma_destroy_buffer(vk_ctx()->vma, snapshot->buffer, snapshot->allocation);
    free(snapshot);
}

static void pool_index_snapshot_cancel(void *arg, int may_have_executed) {
    (void)may_have_executed;
    pool_index_snapshot_release(arg);
}

void vk_exec_pool_index_inputs_commit(VkExecGraphicsDraw *draw, int finite) {
    PoolIndexInputs *inputs = draw->pool_index_inputs;
    if (!inputs) return;
    if (finite) {
        inputs->finite = 1;
        return;
    }
    for (uint32_t i = 0; i < inputs->count; i++) {
        PoolIndexInput *input = &inputs->values[i];
        pool_index_snapshot_release(input->snapshot);
        vk_mem_span_capture_release(&input->native);
        free(input->ranges);
    }
    free(inputs);
    draw->pool_index_inputs = NULL;
}

static int pool_index_c0_word(const VkExec *ex, int stage, uint32_t offset, uint32_t *out) {
    int base = c0_ssbo_base(stage);
    // Restrict this evaluation to authored direct storage rows in the ordinary graphics bank.
    if (!c0_on() || (stage != NVN_STAGE_FS && stage != NVN_STAGE_VS) ||
        offset < (uint32_t)base || offset > (uint32_t)base + 16 * 16 - sizeof *out) return 0;
    uint8_t bank[VK_C0_BYTES];
    const uint32_t groups[3] = {0};
    c0_capture_bytes(bank, ex, stage, groups, 0, 0, NULL);
    memcpy(out, bank + offset, sizeof *out);
    return 1;
}

static int pool_index_input_current(const VkExec *ex, RcRegistryPosition read, const PoolIndexInput *input) {
    if (input->kind == POOL_INDEX_C0) {
        uint32_t word;
        return pool_index_c0_word(ex, input->stage, input->byte_offset, &word) && word == input->word;
    }
    const p_bind_buf *bound = input->kind == POOL_INDEX_STORAGE ? &ex->ssbo[input->stage][input->slot] :
                                                                &ex->ubo[input->stage][input->slot - 3];
    if (bound->addr != input->bound.addr || bound->size != input->bound.size) return 0;
    if (input->kind == POOL_INDEX_UNIFORM) return vk_usnap_lease_valid_at(&input->lease, read);
    if (!input->native || !vk_mem_span_capture_current(input->native, &input->span)) return 0;
    return input->kind != POOL_INDEX_INLINE ||
        vk_exec_uniform_update_native(ex, bound->addr, input->descriptor.range, &input->span, input->native) ==
            VK_EXEC_UNIFORM_UPDATE_READY;
}

static int pool_index_inputs_current(const VkExec *ex, const VkExecGraphicsDraw *draw) {
    const PoolIndexInputs *inputs = draw->pool_index_inputs;
    if (!inputs || !inputs->finite) return 1;
    if (rc_registry_position_compare(draw->read_position, vk_exec_resource_position())) return 0;
    for (uint32_t i = 0; i < inputs->count; i++)
        if (!pool_index_input_current(ex, draw->read_position, &inputs->values[i])) return 0;
    return 1;
}

static int pool_index_uniform_capture(VkExec *ex, RcRegistryPosition read, PoolIndexInput *input) {
    if (input->slot < 3 || input->slot - 3 >= 18) return 0;
    input->bound = ex->ubo[input->stage][input->slot - 3];
    uint64_t size = input->bound.size < LIM.ubo_max ? input->bound.size : LIM.ubo_max;
    if (!input->bound.addr || !size) return 0;
    VkUsnapResolveResult result = vk_usnap_resolve_at(input->bound.addr, size, LIM.ubo_align, read,
                                                    &input->descriptor, &input->lease);
    if (result == VK_USNAP_RESOLVE_READY) {
        const uint8_t *map = vk_usnap_map();
        if (!map) return 0;
        input->kind = POOL_INDEX_UNIFORM;
        input->bytes = map + input->descriptor.offset;
        return 1;
    }
    if (result != VK_USNAP_RESOLVE_ORDERED_PRODUCER && result != VK_USNAP_RESOLVE_SOURCE_ADVANCED) return 0;
    if (vk_mem_span_native_input(input->bound.addr, size, 0, &input->span, &input->native) != RC_REGISTRY_OK ||
        input->span.offset % LIM.ubo_align ||
        vk_exec_uniform_update_native(ex, input->bound.addr, size, &input->span, input->native) !=
            VK_EXEC_UNIFORM_UPDATE_READY) return 0;
    input->kind = POOL_INDEX_INLINE;
    input->descriptor = (VkDescriptorBufferInfo){input->span.buffer, input->span.offset, size};
    return 1;
}

static PoolIndexSnapshot *pool_index_snapshot_create(uint64_t bytes, int host, VmaAllocationInfo *mapped) {
    PoolIndexSnapshot *snapshot = calloc(1, sizeof *snapshot);
    if (!snapshot) return NULL;
    snapshot->refs = 1;
    VkBufferCreateInfo info;
    VmaAllocationCreateInfo placement;
    scratch_chunk_specs(bytes, &info, &placement);
    if (!host) placement = (VmaAllocationCreateInfo){.usage=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    RcVmaRequest request = {.producer = RC_BUDGET_BUFFER};
    VkResult result = resource_core_vma_create_buffer(&request, vk_ctx()->vma, &info, &placement,
                                                      &snapshot->buffer, &snapshot->allocation, mapped, NULL);
    if (result == VK_SUCCESS) return snapshot;
    if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "allocating a finite bindless storage input");
    free(snapshot);
    return NULL;
}

static int pool_index_storage_capture(VkExec *ex, RcRegistryPosition read, PoolIndexInput *input) {
    const GfxShaderRes *res = input->resource;
    const p_bind_buf *bound = effect_storage_fixed(ex, input->stage, res);
    if (!bound || (res->flags & 1) || !rc_registry_provisional_read_current(rc_registry_runtime(), read)) return 0;
    int uniform;
    input->slot = ssbo_slot(res, input->stage, &uniform);
    input->bound = *bound;
    input->kind = POOL_INDEX_STORAGE;
    EffectStorageCapture storage;
    if (!effect_storage_capture_span(res, bound->addr, bound->size,
                                     vk_exec_mirror_input_policy(ex, 1), &storage)) return 0;
    input->native = storage.native;
    input->span = storage.span;
    input->ranges = storage.mapped;
    input->range_count = storage.mapped_count;
    input->descriptor.range = storage.size;
    if (!storage.visible) return 1;

    VmaAllocationInfo mapped;
    PoolIndexSnapshot *snapshot = pool_index_snapshot_create(storage.size, 1, &mapped);
    if (!snapshot) return 0;
    VkExecHostInputRead hold = {0};
    if (mapped.pMappedData &&
        vk_exec_host_input_begin(input->native, &storage.span, storage.addr, storage.size, read, &hold) ==
            VK_EXEC_HOST_INPUT_READY) {
        memcpy(mapped.pMappedData, hold.bytes, storage.size);
        if (vk_exec_host_input_finish(&hold) == VK_EXEC_HOST_INPUT_READY) {
            input->snapshot = snapshot;
            input->descriptor.buffer = snapshot->buffer;
            input->bytes = mapped.pMappedData;
            return 1;
        }
    }
    pool_index_snapshot_release(snapshot);
    // If CPU bytes are not visible, the retained native binding can still supply an ordered GPU snapshot.
    return 1;
}

static void pool_index_snapshot_record(uint64_t fence, void *context) {
    PoolIndexSnapshot *snapshot = context;
    __atomic_add_fetch(&snapshot->refs, 1, __ATOMIC_RELAXED);
    vk_completion_add_owned(fence, pool_index_snapshot_release, pool_index_snapshot_cancel, snapshot);
}

int vk_exec_pool_index_inputs_resolve(VkExec *ex, VkExecGraphicsDraw *draw) {
    PoolIndexInputs *inputs = draw->pool_index_inputs;
    PoolIndexInput *input = NULL;
    if (!inputs) return 0;
    for (uint32_t i = 0; i < inputs->count; i++) {
        PoolIndexInput *entry = &inputs->values[i];
        if (!entry->word_count || entry->gpu_words_ready) continue;
        if (input) return 0; // One actual ordered copy covers all words from the selected table.
        input = entry;
    }
    if (!input || !pool_index_input_current(ex, draw->read_position, input)) return 0;
    VkBufferCopy words[16];
    for (uint32_t i = 0; i < input->word_count; i++)
        words[i] = (VkBufferCopy){input->offsets[i], (VkDeviceSize)i * 4, 4};
    VmaAllocationInfo unused;
    PoolIndexSnapshot *snapshot = pool_index_snapshot_create(input->descriptor.range, 0, &unused);
    if (!snapshot) return 0;
    RcAdmissionVector peak;
    VkDeviceSize bytes = (VkDeviceSize)input->word_count * 4;
    VkResult result = vk_staging_prepare_plan(bytes, &snapshot->readback, &peak);
    if (result == VK_SUCCESS) result = vk_staging_prepare_allocate(&snapshot->readback, NULL, 0);
    if (result != VK_SUCCESS) {
        if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "allocating finite bindless readback");
        pool_index_snapshot_release(snapshot);
        return 0;
    }
    VkExecNativeInputCopy copy = {snapshot->buffer, snapshot->readback.buffer, input->descriptor.range,
                                 words, input->word_count, pool_index_snapshot_record, snapshot};
    VkSyncProgressResult progress = vk_exec_copy_native_input(ex, &input->span, input->native, input->ranges,
                                                               input->range_count, draw->read_position, &copy);
    if (progress == VK_SYNC_PROGRESS_COMPLETE) {
        result = vmaInvalidateAllocation(vk_ctx()->vma, snapshot->readback.allocation, 0, bytes);
        if (result == VK_SUCCESS) memcpy(input->words, snapshot->readback.map, (size_t)bytes);
        else vk_device_lost_check(result, "reading finite bindless indices");
        vk_staging_prepare_cancel(&snapshot->readback);
    }
    if (progress != VK_SYNC_PROGRESS_COMPLETE || result != VK_SUCCESS) {
        pool_index_snapshot_release(snapshot);
        return 0;
    }
    input->snapshot = snapshot;
    input->descriptor.buffer = snapshot->buffer;
    input->recorded_copy = input->gpu_words_ready = 1;
    return 1;
}

int vk_exec_pool_index_read_word(VkExec *ex, VkExecGraphicsDraw *draw, int stage, int resource_kind,
                                 const GfxShaderRes *resource, uint32_t byte_offset, uint32_t *out) {
    if (!draw || !resource || !out || stage < 0 || stage >= 8 || draw->fallback ||
        ex->dc->mo_ovr_on || ex->dc->sf_mvprev || (byte_offset & 3) ||
        rc_registry_position_compare(draw->read_position, vk_exec_resource_position())) return 0;
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();
    PoolIndexInputs *inputs = draw->pool_index_inputs;
    if (!inputs && !(draw->pool_index_inputs = inputs = calloc(1, sizeof *inputs))) return 0;
    PoolIndexInput *input = NULL;
    for (uint32_t i = 0; i < inputs->count; i++) {
        PoolIndexInput *entry = &inputs->values[i];
        if (entry->resource == resource && entry->stage == stage &&
            (entry->kind != POOL_INDEX_C0 || entry->byte_offset == byte_offset)) {
            input = entry;
            break;
        }
    }
    if (!input) {
        if (inputs->count == sizeof inputs->values / sizeof inputs->values[0]) return 0;
        input = &inputs->values[inputs->count];
        *input = (PoolIndexInput){.resource=resource,.stage=stage,.slot=resource->slot,.byte_offset=byte_offset};
        int valid = 0;
        if (resource_kind == GFX_RES_UBO && input->slot == 0) {
            valid = pool_index_c0_word(ex, stage, byte_offset, &input->word);
        } else if (resource_kind == GFX_RES_UBO) {
            valid = pool_index_uniform_capture(ex, draw->read_position, input);
        } else if (resource_kind == GFX_RES_SSBO) {
            valid = pool_index_storage_capture(ex, draw->read_position, input);
        }
        if (!valid) {
            pool_index_snapshot_release(input->snapshot);
            vk_mem_span_capture_release(&input->native);
            free(input->ranges);
            return 0;
        }
        inputs->count++;
    }
    if (!pool_index_input_current(ex, draw->read_position, input)) return 0;
    if (input->kind == POOL_INDEX_C0) {
        *out = input->word;
        return 1;
    }
    uint64_t range = input->descriptor.range;
    if (byte_offset > range || sizeof *out > range - byte_offset) return 0;
    if (input->kind == POOL_INDEX_INLINE)
        return upd_read_uniform(ex, input->bound.addr + byte_offset, sizeof *out, out) == VK_EXEC_UNIFORM_UPDATE_READY;
    if (input->bytes) {
        memcpy(out, input->bytes + byte_offset, sizeof *out);
        return 1;
    }
    for (uint32_t i = 0; i < input->word_count; i++) if (input->offsets[i] == byte_offset) {
        if (!input->gpu_words_ready) return 2;
        *out = input->words[i];
        return 1;
    }
    if (input->gpu_words_ready || input->word_count == sizeof input->offsets / sizeof input->offsets[0]) return 0;
    input->offsets[input->word_count++] = byte_offset;
    return 2;
}

static int pool_index_bind_active(const VkExec *ex) {
    const VkExecGraphicsDraw *draw = graphics_current;
    return draw && draw->pool_index_inputs && draw->pool_index_inputs->finite &&
        !ex->dc->mo_ovr_on && !ex->dc->sf_mvprev;
}

static int pool_index_bind_layout(VkExec *ex, const VkPipeInfo *info) {
    VkExecGraphicsDraw *draw = graphics_current;
    if (!pool_index_inputs_current(ex, draw) || info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS) return 0;
    const PoolIndexInputs *inputs = draw->pool_index_inputs;
    for (uint32_t i = 0; i < inputs->count; i++) {
        const PoolIndexInput *input = &inputs->values[i];
        int found = 0;
        for (uint32_t j = 0; j < info->n_bindings; j++) {
            const VkPipeBinding *b = &info->bindings[j];
            if (b->res == input->resource && nvn_stage_of(b->stage) == input->stage) {
                found = 1;
                break;
            }
        }
        if (!found) return 0;
        for (uint32_t j = 0; j < input->range_count; j++)
            if (!vk_exec_effects_read_allowed_range(input->ranges[j].range, 0)) return 0;
    }
    return 1;
}

static int pool_index_bind_input(VkExec *ex, int stage, int slot, const GfxShaderRes *resource,
                                  VkDescriptorBufferInfo *out) {
    if (!pool_index_bind_active(ex)) return 0;
    VkExecGraphicsDraw *draw = graphics_current;
    PoolIndexInputs *inputs = draw->pool_index_inputs;
    for (uint32_t i = 0; i < inputs->count; i++) {
        PoolIndexInput *input = &inputs->values[i];
        if (input->stage != stage || input->kind == POOL_INDEX_C0 ||
            (resource ? (input->kind != POOL_INDEX_STORAGE || input->resource != resource) :
                        (input->kind == POOL_INDEX_STORAGE || input->slot != slot))) continue;
        int valid = pool_index_input_current(ex, draw->read_position, input);
        if (valid && input->kind == POOL_INDEX_INLINE && !input->recorded) {
            VkMemSpanCapture *hold = vk_mem_span_capture_retain(input->native);
            valid = vk_mem_span_record_input(hold, &input->span);
            if (valid) vk_exec_record_native_input_provider(ex, &hold);
            vk_mem_span_capture_release(&hold);
        }
        if (!valid) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "finite pool input descriptor changed");
            *out = (VkDescriptorBufferInfo){0};
            return 1;
        }
        if (input->snapshot && !input->recorded_copy) {
            pool_index_snapshot_record(ex->fence, input->snapshot);
            input->recorded_copy = 1;
        }
        input->recorded = 1;
        *out = input->descriptor;
        ex->dc->pb_spoiled = 1;
        return 1;
    }
    return 0;
}
