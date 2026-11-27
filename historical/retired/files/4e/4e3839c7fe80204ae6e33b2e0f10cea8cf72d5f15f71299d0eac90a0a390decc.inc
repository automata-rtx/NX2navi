static int cpu_sample_attachment_disjoint(RcSourceRange source, VkImage sampled, const VkExecTarget *target) {
    if (!target->image) return 1;
    if (target->image == sampled || !target->tex || !target->img || target->img->gone) return 0;
    RcSourceRange attachment = {1, (uintptr_t)target->tex->mem, target->tex->L.size};
    // A target can name an alternate representation. When its original backing and represented address disagree,
    // leave both its current feedback decision and any sampled aliases with the working path.
    return attachment.offset == target->img->addr && rc_range_valid(attachment) && !rc_range_overlap(source, attachment);
}

static int cpu_sample_feedback_slot_locked(int id, uint16_t type, const VkExec *ex,
                                            VkCpuSampleFeedbackProof *proof, Tex **selected) {
    if (!vk_cpu_sample_candidate_locked(id)) return 0;
    const TexSlot *slot = &tslots[id];
    if (!vk_cpu_sample_direct_type(type)) return 0;
    int array = slot->t.d.target == NVN_TEXTURE_TARGET_2D_ARRAY;
    int volume = slot->t.d.target == NVN_TEXTURE_TARGET_3D;
    if ((type == 4) != volume) return 0;
    int array_view = (type & 0x100) != 0;
    if (array != array_view && !(slot->cpu_sample_astc_policy && array)) return 0;
    if (array_view && slot->has_view && slot->v.set_target &&
        slot->v.target != NVN_TEXTURE_TARGET_2D_ARRAY) return 0;
    const uint64_t address = (uintptr_t)slot->t.mem;
    RcSourceRange source = {1, address, slot->t.L.size};
    const uint64_t sources = vk_texture_table_source_serial_locked();
    const uint64_t mapping = mem_mapping_serial();
    const uint64_t registration = sinfo[id] >> 16;
    const RcRegistryPosition at = vk_exec_resource_position();
    Tex *entry;
    // The source journal serial changes whenever a resident entry is linked, removed or replaced.
    // Read the saved pointer only under the texture lock after checking that lifetime and the authored slot.
    const int carried = proof && sources != UINT64_MAX && registration && mapping && proof->slot == id && proof->type == type &&
        proof->source_serial == sources && proof->mapping == mapping && proof->registration == registration &&
        proof->pass == ex->pass_serial && rc_registry_position_valid(at) &&
        !rc_registry_position_compare(proof->position, at);
    if (carried) {
        entry = (Tex *)proof->entry;
    } else {
        if (!mem_mapping_range_unchanged(address, source.size, slot->cpu_sample_mapping)) return 0;
        TexKey key;
        make_key(&slot->t, &key);
        entry = nvn_hm_get(&by_key, &key);
        const Tex *alias = nvn_hm_get(&by_addr, &address);
        if (alias && (alias != entry || alias->next_at)) return 0;
    }
    if (entry && (entry->pub.gpu_owned || entry->material_writable || entry->superseded || entry->overwritten)) return 0;
    // Even a still-valid cached resolution may be an alias. The direct class only owns its original entry.
    if (id >= 0 && slot->ce && slot->cgen == agen[sinfo[id] & 0xffff] && slot->ce != entry) return 0;
    VkImage sampled = entry ? entry->pub.image : VK_NULL_HANDLE;
    for (uint32_t i = 0; i < ex->pass_ncolor; i++)
        if (!cpu_sample_attachment_disjoint(source, sampled, &ex->color[i])) return 0;
    if (!cpu_sample_attachment_disjoint(source, sampled, &ex->depth)) return 0;
    if (proof && !carried && sources != UINT64_MAX && registration && mapping && mapping == mem_mapping_serial() &&
        rc_registry_position_valid(at))
        *proof = (VkCpuSampleFeedbackProof){.position = at, .source_serial = sources, .registration = registration,
            .mapping = mapping, .entry = (uintptr_t)entry, .pass = ex->pass_serial, .slot = id, .type = type};
    if (selected) *selected = entry;
    return 1;
}

int vk_cpu_sample_feedback_disjoint_locked(int id, uint16_t type, const VkExec *ex, VkCpuSampleFeedbackProof *proof) {
    return cpu_sample_feedback_slot_locked(id, type, ex, proof, NULL);
}

