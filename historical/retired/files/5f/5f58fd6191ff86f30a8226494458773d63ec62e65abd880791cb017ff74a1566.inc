static int cpu_sample_attachment_disjoint(RcSourceRange source, VkImage sampled, const VkExecTarget *target) {
    if (!target->image) return 1;
    if (target->image == sampled || !target->tex || !target->img || target->img->gone) return 0;
    RcSourceRange attachment = {1, (uintptr_t)target->tex->mem, target->tex->L.size};
    // A target can name an alternate representation. When its original backing and represented address disagree,
    // leave both its current feedback decision and any sampled aliases with the working path.
    return attachment.offset == target->img->addr && rc_range_valid(attachment) && !rc_range_overlap(source, attachment);
}

static int cpu_sample_feedback_slot_locked(const TexSlot *slot, int id, uint16_t type, const VkExec *ex) {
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
    if (!mem_mapping_range_unchanged(address, source.size, slot->cpu_sample_mapping)) return 0;
    TexKey key;
    make_key(&slot->t, &key);
    const Tex *entry = nvn_hm_get(&by_key, &key);
    const Tex *alias = nvn_hm_get(&by_addr, &address);
    if ((alias && (alias != entry || alias->next_at)) || (entry &&
        (entry->pub.gpu_owned || entry->material_writable || entry->superseded || entry->overwritten))) return 0;
    // Even a still-valid cached resolution may be an alias. The direct class only owns its original entry.
    if (id >= 0 && slot->ce && slot->cgen == agen[sinfo[id] & 0xffff] && slot->ce != entry) return 0;
    VkImage sampled = entry ? entry->pub.image : VK_NULL_HANDLE;
    for (uint32_t i = 0; i < ex->pass_ncolor; i++)
        if (!cpu_sample_attachment_disjoint(source, sampled, &ex->color[i])) return 0;
    return cpu_sample_attachment_disjoint(source, sampled, &ex->depth);
}

int vk_cpu_sample_feedback_disjoint_locked(int id, uint16_t type, const VkExec *ex) {
    return vk_cpu_sample_candidate_locked(id) && cpu_sample_feedback_slot_locked(&tslots[id], id, type, ex);
}

