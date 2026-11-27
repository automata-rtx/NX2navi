
static int native_rmw_word_overlap(uint64_t offset, uint64_t size, uint64_t word) {
    return size && (word < offset ? offset - word < 4 : word - offset < size);
}

static int native_rmw_tail_supported(const PoolRec *pool, uint64_t word) {
    if (nsnl > RMW_SNAPSHOT_LIMIT) return 0;
    for (int i = 0; i < nwbl; ++i)
        if (wbl[i].r == pool && native_rmw_word_overlap(wbl[i].off, wbl[i].size, word)) return 0;
    return 1;
}

static int native_rmw_tail_plan(NativeRmwTail *tail, uint64_t scene) {
    if (!tail || !RW.scene || RW.word_count > RMW_WORD_LIMIT || nsnl > RMW_SNAPSHOT_LIMIT) return 0;
    for (VkMemNativeRmwWord *r = RW.scene; r; r = r->next) {
        if (r->output.scene != scene || !r->body || !r->marker_generation || r->tail_recorded) return 0;
        const SnapWord target = {r->descriptor.pool, r->source.native.native.offset};
        if (!native_rmw_tail_supported(target.r, target.off)) return 0;
        size_t slot = 0;
        for (; slot < tail->count; ++slot) {
            const SnapWord prior = tail->words[slot];
            if (prior.r == target.r && prior.off >= target.off) break;
            if ((uintptr_t)prior.r > (uintptr_t)target.r) break;
        }
        if (slot < tail->count && tail->words[slot].r == target.r && tail->words[slot].off == target.off) {
            const VkMemNativeRmwWord *first = tail->owners[slot];
            if (first->source.mirror != r->source.mirror || first->source.import != r->source.import ||
                !rc_range_equal(first->source.native.interval.range, r->source.native.interval.range) ||
                first->source.native.interval.mapping != r->source.native.interval.mapping ||
                first->source.native.native.allocation != r->source.native.native.allocation ||
                first->source.native.native.incarnation != r->source.native.native.incarnation)
                return 0;
            continue;
        }
        if (tail->count == RMW_WORD_LIMIT) return 0;
        memmove(tail->words + slot + 1, tail->words + slot, (tail->count - slot) * sizeof *tail->words);
        memmove(tail->owners + slot + 1, tail->owners + slot, (tail->count - slot) * sizeof *tail->owners);
        tail->words[slot] = target;
        tail->owners[slot] = r;
        tail->count++;
    }
    return snapshot_partition(snl, (size_t)nsnl, tail->words, tail->count, tail->ordinary,
        sizeof tail->ordinary / sizeof tail->ordinary[0], &tail->ordinary_count, tail->preimages,
        sizeof tail->preimages / sizeof tail->preimages[0], &tail->preimage_count);
}

static VkDescriptorBufferInfo native_rmw_window(VkBuffer buffer, uint64_t offset, uint32_t *word) {
    const uint64_t align = vk_ctx()->props.limits.minStorageBufferOffsetAlignment;
    const uint64_t base = offset & ~(align - 1);
    *word = (uint32_t)((offset - base) / 4);
    return (VkDescriptorBufferInfo){buffer, base, offset - base + 4};
}

static void native_rmw_dispatch(VkCommandBuffer cb, const VkMemNativeRmwWord *owner, VkBuffer source,
                                uint64_t source_offset, uint32_t mode) {
    const uint64_t offset = owner->source.native.native.offset;
    uint32_t pc[4] = {mode};
    VkDescriptorBufferInfo buffers[4] = {
        native_rmw_window(source, source_offset, &pc[1]),
        native_rmw_window(owner->source.mirror, offset, &pc[2]),
        {owner->marker, 0, 2 * sizeof(uint32_t)},
        native_rmw_window(owner->source.import, offset, &pc[3]),
    };
    VkWriteDescriptorSet writes[4];
    for (uint32_t i = 0; i < 4; ++i)
        writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = i, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &buffers[i]};
    rec_push(RW.push, cb, VK_PIPELINE_BIND_POINT_COMPUTE, RW.layout, 0, 4, writes);
    vkCmdPushConstants(cb, RW.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(cb, 1, 1, 1);
}

static int native_rmw_tail_record(VkCommandBuffer cb, const NativeRmwTail *tail, CpuVisibility *visibility) {
    int recorded = 2;
    mbarrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
             VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, RW.pipeline);
    for (size_t i = 0; i < tail->count; ++i) {
        const VkMemNativeRmwWord *owner = tail->owners[i];
        for (VkMemNativeRmwWord *r = RW.scene; r; r = r->next) {
            if (r->descriptor.pool != tail->words[i].r || r->source.native.native.offset != tail->words[i].off) continue;
            native_rmw_dispatch(cb, owner, r->marker, 0, 0);
            recorded += 3;
        }
        int had_snapshot = 0;
        for (size_t j = 0; j < tail->preimage_count; ++j) {
            const SnapWordPreimage *p = &tail->preimages[j];
            if (p->word != i) continue;
            native_rmw_dispatch(cb, owner, chunks[p->pre.chunk].buf, p->pre.soff, 1);
            had_snapshot = 1;
            recorded += 3;
        }
        mbarrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        native_rmw_dispatch(cb, owner, owner->marker, 0, 2);
        recorded += 4;
        if (had_snapshot)
            cpu_visibility_add(visibility, tail->words[i].r, tail->words[i].off, 4);
        tail->words[i].r->wb_fence = owner->output.scene;
    }
    mbarrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
             VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
             VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    for (VkMemNativeRmwWord *r = RW.scene; r; r = r->next) r->tail_recorded = 1;
    RW.scene = NULL;
    RW.word_count = 0;
    return recorded + 1;
}

