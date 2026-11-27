"""Observe the exact ordinary Vk122 binding path and active attachment set."""
def bind_reader(results, change, source):
    change("vk_native_output_read.inc", "static int native_output_read_candidate(VkExec *ex, const VkPipeInfo *info) {",
        """enum { VN_READ_READY, VN_READ_FEEDBACK, VN_READ_TONEMAP, VN_READ_SUBSTITUTION,
       VN_READ_NO_OUTPUT, VN_READ_LAYOUT };
static _Thread_local unsigned native_output_bind_outcome;

static unsigned native_output_read_path(VkExec *ex, const VkPipeInfo *info) {""")
    change("vk_native_output_read.inc",
        """    if (info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS || ex->nfbl ||
        ex->tonemap_extent.width || vk_dlaa_swap_img || !vk_native_output_read_possible()) return 0;
    for (uint32_t j = 0; j < info->n_bindings; ++j)
        if (native_output_read_binding(&info->bindings[j])) return 1;
    return 0;""",
        """    if (info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS) return VN_READ_LAYOUT;
    if (ex->nfbl) return VN_READ_FEEDBACK;
    if (ex->tonemap_extent.width) return VN_READ_TONEMAP;
    if (vk_dlaa_swap_img) return VN_READ_SUBSTITUTION;
    if (!vk_native_output_read_possible()) return VN_READ_NO_OUTPUT;
    for (uint32_t j = 0; j < info->n_bindings; ++j)
        if (native_output_read_binding(&info->bindings[j])) return VN_READ_READY;
    return VN_READ_LAYOUT;""")
    change("vk_native_output_read.inc", "    if (found <= 0) {\n",
        """    if (vk_gpu_output_observer_on())
        native_output_bind_outcome = found > 0 ? 1 : !found ? 2 : 3 + (unsigned)reason;
    if (found <= 0) {""")
    change("vk_native_output_read.inc", "    if (!native) return 0;",
        """    if (!native) {
        if (vk_gpu_output_observer_on()) native_output_bind_outcome = 9;
        return 0;
    }""")

    change("vk_gpu_output_observer_draw.inc", "    unsigned opcode;\n} GpuOutputDraw;",
        """    unsigned opcode, route, gate, bind_outcome;
    VkImageLayout layout;
} GpuOutputDraw;""")
    change("vk_gpu_output_observer_draw.inc",
        "static void gpu_output_capture(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *slots, unsigned opcode) {",
        r'''enum { VN_BIND_LIVE, VN_BIND_RETAINED, VN_BIND_PREPARED, VN_BIND_BIND_MEMO,
       VN_BIND_DESCRIPTOR_MEMO, VN_BIND_TEXTURE_MEMO };

static int gpu_output_memo_image(const VkExec *ex, const VkPipeInfo *info, unsigned index, VkDescriptorImageInfo *out) {
    const DescriptorState *state = &ex->dc->B.descriptors[0];
    const DsSig *sig = &ex->dc->DS[0];
    const unsigned offset = index * sizeof(VkDescSlot);
    if (info->layout != state->layout) return 0;
    if (info->push1) {
        if (!state->pushed[1]) return 0;
        if (state->push_packet[1]) {
            if (offset + sizeof(VkDescSlot) > state->push_packet[1]->bytes) return 0;
            *out = state->push_packet[1]->data[index].image;
        } else {
            if (offset + sizeof(VkDescSlot) > sig->pn[1]) return 0;
            memcpy(out, sig->psig[1] + offset, sizeof *out);
        }
    } else {
        if (!state->bound[1] || state->bound[1] != state->last[1] || state->last_layout[1] != info->set_layout1) return 0;
        if (state->last_packet[1]) {
            if (offset + sizeof(VkDescSlot) > state->last_packet[1]->bytes) return 0;
            *out = state->last_packet[1]->data[index].image;
        } else {
            if (offset + sizeof(VkDescSlot) > sig->n[1]) return 0;
            memcpy(out, sig->sig[1] + offset, sizeof *out);
        }
    }
    return 1;
}

static void gpu_output_capture(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *slots, unsigned opcode,
                               unsigned route, unsigned gate) {''')
    change("vk_gpu_output_observer_draw.inc",
        "    for (unsigned i = 0, at = 0; i < info->n_bindings; ++i) {",
        "    for (unsigned i = 0, at = 0, set1_at = 0; i < info->n_bindings; ++i) {")
    change("vk_gpu_output_observer_draw.inc",
        """        at += binding->count ? binding->count : 1;
        if (!res ||""",
        """        at += binding->count ? binding->count : 1;
        if (!binding->set) set1_at = at;
        if (!res ||""")
    change("vk_gpu_output_observer_draw.inc",
        "        const VkDescriptorImageInfo *actual = &slots[index].image;",
        """        VkDescriptorImageInfo memo;
        if (!slots && (write || index < set1_at || !gpu_output_memo_image(ex, info, index - set1_at, &memo))) continue;
        const VkDescriptorImageInfo *actual = slots ? &slots[index].image : &memo;""")
    change("vk_gpu_output_observer_draw.inc",
        """                                    .fence = ex->fence, .handle = handle, .opcode = write ? OP_DISPATCH : OP_DRAW_IDX};""",
        """            .fence = ex->fence, .handle = handle, .opcode = write ? OP_DISPATCH : OP_DRAW_IDX,
            .route = route, .gate = gate, .bind_outcome = native_output_bind_outcome, .layout = actual->imageLayout};""")

    change("vk_exec_draw.c", "    if (vk_gpu_output_observer_on()) gpu_output_draw.exec = NULL;",
        """    const int observe_output = vk_gpu_output_observer_on();
    unsigned observe_route = VN_BIND_LIVE;
    if (observe_output) {
        gpu_output_draw.exec = NULL;
        native_output_bind_outcome = 0;
    }""")
    change("vk_exec_draw.c", "    int native_output_read = native_output_read_candidate(ex, info);",
        """    const unsigned read_gate = native_output_read_path(ex, info);
    int native_output_read = read_gate == VN_READ_READY;""")
    change("vk_exec_draw.c",
        """            BS.bind_skip++;
            ex->recorded++;""",
        """            BS.bind_skip++;
            if (observe_output) gpu_output_capture(ex, info, NULL, native_opcode, VN_BIND_BIND_MEMO, read_gate);
            ex->recorded++;""")
    change("vk_exec_draw.c",
        """        RWT_CALL(RWT_STAGE_RESOLVE, prepared_resolve(ex, prepared, prep_mode == 2));""",
        """        RWT_CALL(RWT_STAGE_RESOLVE, prepared_resolve(ex, prepared, prep_mode == 2));
        observe_route = VN_BIND_PREPARED;""")
    change("vk_exec_draw.c",
        """                    if (native_output_read && h && native_output_read_binding(b)) {""",
        """                    const int observe_read = observe_output && h && native_output_read_binding(b);
                    if (native_output_read && h && native_output_read_binding(b)) {""")
    change("vk_exec_draw.c",
        """                            o[k].w[2] = (uint32_t)o[k].image.imageLayout;
                            continue;
                        }
                    }
                    if (native_content""",
        """                            o[k].w[2] = (uint32_t)o[k].image.imageLayout;
                            if (observe_read) observe_route = VN_BIND_RETAINED;
                            continue;
                        }
                    }
                    if (native_content""")
    change("vk_exec_draw.c",
        """                    if (pb_take(ex, b, nd + k, k, &o[k])) continue;""",
        """                    if (pb_take(ex, b, nd + k, k, &o[k])) {
                        if (observe_read) observe_route = VN_BIND_DESCRIPTOR_MEMO;
                        continue;
                    }""")
    change("vk_exec_draw.c",
        """                        cx->bind_images[nd + k] = m->image;
                        o[k].image.imageLayout =""",
        """                        cx->bind_images[nd + k] = m->image;
                        if (observe_read) observe_route = VN_BIND_TEXTURE_MEMO;
                        o[k].image.imageLayout =""")
    change("vk_exec_draw.c", "    if (vk_gpu_output_observer_on()) gpu_output_capture(ex, info, d, native_opcode);",
        "    if (observe_output) gpu_output_capture(ex, info, d, native_opcode, observe_route, read_gate);")

    insert = r'''
static void gpu_output_read_cause(VkExec *ex, const GpuOutputDraw *draw, int64_t world) {
    static const char *const paths[] = {"live", "retained", "prepared", "bind-memo", "descriptor-memo", "texture-memo"};
    static const char *const gates[] = {"eligible", "feedback-set", "tonemap", "substitution", "no-output-watch", "layout"};
    static const char *const command_fates[] = {"unknown", "recording", "sealed", "handed", "abandoned"};
    const RcInterval input = draw->source.selected.interval;
    RcRegistryPosition output = draw->position;
    output.ordinal |= 1;
    VkNativeOutputReason reason = {0};
    int watched = vk_native_output_reason_read(input, output, &reason);
    int among_feedback = in_fbl(ex, draw->source.image);
    unsigned aliases = 0, exact_attachments = 0;
    int attachment_unknown = 0;
    uint32_t alias_slot = 0;
    VkImage alias_image = VK_NULL_HANDLE;
    RcSourceRange alias_range = {0};
    for (uint32_t bits = ex->target_binding_mask; bits; bits &= bits - 1) {
        unsigned index = (unsigned)__builtin_ctz(bits);
        const VkExecTargetBinding *attachment = &ex->target_bindings[index];
        VkImage image = (VkImage)(uintptr_t)attachment->binding.image;
        exact_attachments += image == draw->source.image;
        VkNativeEffectSet effects = {.topology = vk_native_effect_topology()};
        vk_native_effect_note_observed(&effects, attachment->range.offset, attachment->range.size, image, 0, VN_OUT_OBS_IMAGE);
        attachment_unknown |= effects.unknown;
        for (uint32_t i = 0; i < effects.count; ++i) {
            if (!rc_range_overlap(input.range, effects.extents[i].range)) continue;
            if (!aliases++) {
                alias_slot = index;
                alias_image = image;
                alias_range = effects.extents[i].range;
            }
        }
    }
    const char *fate = command_fates[vk_gpu_output_batch_fate(reason.block_batch)];
    rt_log("resource-core native-output reader-cause world_us=%lld scene=%llu ordinal=%llu "
           "path=%s gate=%s bind_outcome=%u image=%#llx view=%#llx layout=%u nfbl=%d feedback_self=%d "
           "active_mask=%#x exact_attachment=%u canonical_attachment_aliases=%u alias_unknown=%d alias_slot=%u "
           "alias_image=%#llx alias_backing=%llu alias_offset=%#llx alias_bytes=%#llx "
           "read_backing=%llu read_offset=%#llx read_bytes=%#llx mapping=%llu watched=%d "
           "writer_scene=%llu writer_ordinal=%llu writer_batch=%llu writer_image=%#llx "
           "block_reason=%d block_scene=%llu block_ordinal=%llu block_opcode=%u block_roles=%#x block_slot=%u "
           "block_image=%#llx block_backing=%llu block_offset=%#llx block_bytes=%#llx "
           "record_seen=%d emitted=%d block_batch=%llu block_fate=%s actual_same_image=%d",
           (long long)world, (unsigned long long)draw->position.scene, (unsigned long long)draw->position.ordinal,
           paths[draw->route], gates[draw->gate], draw->bind_outcome,
           (unsigned long long)(uintptr_t)draw->source.image, (unsigned long long)(uintptr_t)draw->view,
           (unsigned)draw->layout, ex->nfbl, among_feedback, ex->target_binding_mask, exact_attachments,
           aliases, attachment_unknown, alias_slot, (unsigned long long)(uintptr_t)alias_image,
           (unsigned long long)alias_range.backing, (unsigned long long)alias_range.offset, (unsigned long long)alias_range.size,
           (unsigned long long)input.range.backing, (unsigned long long)input.range.offset,
           (unsigned long long)input.range.size, (unsigned long long)input.mapping, watched,
           (unsigned long long)reason.writer.scene, (unsigned long long)reason.writer.ordinal,
           (unsigned long long)reason.writer_batch, (unsigned long long)(uintptr_t)reason.writer_image,
           (int)reason.reason, (unsigned long long)reason.blocked.scene, (unsigned long long)reason.blocked.ordinal,
           reason.opcode, reason.roles, reason.slot, (unsigned long long)(uintptr_t)reason.affected_image,
           (unsigned long long)reason.affected.backing, (unsigned long long)reason.affected.offset,
           (unsigned long long)reason.affected.size, reason.record_seen, reason.emitted,
           (unsigned long long)reason.block_batch, fate, reason.actual_same_image);
}
'''
    anchor = "static void gpu_output_issued(VkExec *ex, unsigned opcode, const GfxShader *shader) {"
    change("vk_gpu_output_observer_draw.inc", anchor, insert+'\n'+anchor)
    change("vk_gpu_output_observer_draw.inc", "    const VkGpuOutputObservation *original = writer ? source : &previous.draw.source;",
        """    if (!writer && !strcmp(digest, "690fccc36fd813e8d5130e714fc2d1eb29d8d4543043e23166baf109e64ea37b"))
        gpu_output_read_cause(ex, &draw, world);
    const VkGpuOutputObservation *original = writer ? source : &previous.draw.source;""")
