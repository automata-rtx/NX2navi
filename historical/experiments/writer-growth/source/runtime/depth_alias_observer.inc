enum { DEPTH_AUDIT_PAIRS = 4, DEPTH_AUDIT_SPANS = 4096 };
enum { DEPTH_LATER_SAMPLE = 1, DEPTH_LATER_LOAD = 2, DEPTH_LATER_T2T = 4,
       DEPTH_LATER_T2B = 8, DEPTH_LATER_CLEAR = 16 };

typedef struct {
    RcRegistryPosition cut;
    struct { VkImage image; uint64_t birth; RcInterval map; RcSourceRange guest; } side[2];
    unsigned later;
} DepthAuditWatch;

static DepthAuditWatch depth_audit_watches[DEPTH_AUDIT_PAIRS];
static unsigned depth_audit_counts[2], depth_audit_count;
static uint64_t depth_audit_last_scene[2];
static _Thread_local struct { const VkExec *exec; uint64_t serial; VkDepthAuditAttachment pass; } depth_audit_pass;

int vk_depth_audit_on(void) {
    static int enabled;
    int current = __atomic_load_n(&enabled, __ATOMIC_RELAXED);
    if (!current) {
        current = rt_knob("DIRECT_D32_ALIAS_OBS", "0") ? 2 : 1;
        __atomic_store_n(&enabled, current, __ATOMIC_RELAXED);
    }
    return current == 2;
}

void vk_depth_audit_pass(const VkExec *ex, const VkRenderingAttachmentInfo *depth, VkRect2D render) {
    if (!depth || ex->depth.format != VK_FORMAT_D32_SFLOAT || !vk_depth_audit_on()) return;
    depth_audit_pass.exec = ex;
    depth_audit_pass.serial = ex->pass_serial;
    depth_audit_pass.pass = (VkDepthAuditAttachment){depth->imageView, depth->imageLayout,
        depth->loadOp, depth->storeOp, render};
}

static RcSourceRange depth_audit_guest(const tex_t *texture) {
    return (RcSourceRange){1, (uintptr_t)texture->mem, texture->L.size};
}

static void depth_audit_facts(const VkExec *ex, RcRegistryPosition cut, DepthAuditOperand *out) {
    vk_texture_transfer_fact(out->image, cut, ex->fence, &out->fact);
    out->map_result = VK_NATIVE_MAP_RESULTS;
    if (!out->origin_known) return;
    VkNativeMapping mapping;
    out->map_result = vk_native_mapping_probe(&out->authored, &mapping);
    if (out->map_result == VK_NATIVE_MAP_OK) {
        out->map = mapping.interval;
        out->map_method = 1;
    } else {
        // Physical pools and compatibility virtual windows also have a topology query. Require one
        // known affine segment of this entire original descriptor before comparing backing bytes.
        RcSourceRange guest = depth_audit_guest(&out->authored);
        VkNativeEffectSet ranges = {.topology = vk_native_effect_topology()};
        vk_native_effect_note(&ranges, guest.offset, guest.size, out->image, 0);
        const VkNativeEffectExtent *range = &ranges.extents[0];
        if (!ranges.unknown && ranges.count == 1 && range->mapping && range->address == guest.offset &&
            range->range.size == guest.size) {
            out->map = (RcInterval){range->address, range->mapping, range->range};
            out->map_method = 2;
        }
    }
}

static void depth_audit_log_operand(unsigned witness, const char *side, const DepthAuditOperand *p) {
    const VkTransferPlaneFact *f = &p->fact;
    rt_log("resource-core d32-alias operand witness=%u role=%s "
           "serial=%llu guest=%#llx bytes=%llu origin_known=%u mapped=%u map_result=%u backing=%llu mapping=%llu offset=%llu "
           "image=%p view=%p format=%u layout=%u memory=%p native_offset=%llu native_bytes=%llu birth=%llu owner=%llu "
           "view_range=%u,%u,%u,%u,%u box=%d,%d,%u,%u native_extent=%u,%u authored=%d,%d,%d,%d,0x%x,%u "
           "init=%u,%llu,%llu seed=%llu,%llu predecessor=%llu,%llu,%llu,%llu,%u plane=%llu,%llu,%llu generic=%llu,%llu",
        witness, side, (unsigned long long)p->authored.serial, (unsigned long long)(uintptr_t)p->authored.mem,
        (unsigned long long)p->authored.L.size, p->origin_known, p->map_method, p->map_result,
        (unsigned long long)p->map.range.backing, (unsigned long long)p->map.mapping,
        (unsigned long long)p->map.range.offset, (void *)p->image, (void *)p->view, (unsigned)p->format,
        (unsigned)p->layout, (void *)f->memory, (unsigned long long)f->offset, (unsigned long long)f->size,
        (unsigned long long)f->birth, (unsigned long long)f->owner, p->sub.aspectMask, p->sub.baseMipLevel,
        p->sub.levelCount, p->sub.baseArrayLayer, p->sub.layerCount,
        p->box.offset.x, p->box.offset.y, p->box.extent.width, p->box.extent.height,
        p->native_extent.width, p->native_extent.height,
        p->authored.d.width, p->authored.d.height, p->authored.d.target, p->authored.d.format,
        p->authored.d.flags, p->authored.d.pkg_block_h, f->initialization,
        (unsigned long long)f->initial_position.scene, (unsigned long long)f->initial_position.ordinal,
        (unsigned long long)f->physical_seed.scene, (unsigned long long)f->physical_seed.ordinal,
        (unsigned long long)f->physical_output.scene, (unsigned long long)f->physical_output.ordinal,
        (unsigned long long)f->physical_version, (unsigned long long)f->physical_part, f->fate,
        (unsigned long long)f->plane_output.scene, (unsigned long long)f->plane_output.ordinal,
        (unsigned long long)f->plane_part, (unsigned long long)f->last_effect.scene,
        (unsigned long long)f->last_effect.ordinal);
}

typedef struct {
    RcSourceRange limit, spans[DEPTH_AUDIT_SPANS];
    uint32_t count;
    int invalid;
} DepthAuditSpans;

static void depth_audit_span(void *data, uint64_t offset, uint64_t size) {
    DepthAuditSpans *p = data;
    if (p->invalid || p->count == DEPTH_AUDIT_SPANS || !size || offset >= p->limit.size ||
        size > p->limit.size - offset) { p->invalid = 1; return; }
    const uint64_t first = p->limit.offset + offset;
    if (p->count) {
        RcSourceRange *last = &p->spans[p->count - 1];
        if (last->offset + last->size > first) { p->invalid = 1; return; }
        if (last->offset + last->size == first) { last->size += size; return; }
    }
    p->spans[p->count++] = (RcSourceRange){p->limit.backing, first, size};
}

static int depth_audit_project(const DepthAuditOperand *p, DepthAuditSpans *out) {
    out->limit = p->map.range;
    out->count = 0;
    out->invalid = 0;
    // Limit projection to the observed ordinary one-plane D32 shape. These are possible covered guest bytes,
    // with the actual draw's rasterized pixels or shader coordinates still unknown.
    if (!p->map_method || p->sub.levelCount != 1 || p->sub.layerCount != 1 || p->format != VK_FORMAT_D32_SFLOAT ||
        p->authored.d.format != NVN_FORMAT_DEPTH32F || p->sub.aspectMask != VK_IMAGE_ASPECT_DEPTH_BIT ||
        !p->native_extent.width || !p->native_extent.height || p->sub.baseMipLevel >= 32 ||
        p->authored.d.width <= 0 || p->authored.d.height <= 0 ||
        p->box.offset.x < 0 || p->box.offset.y < 0 || (uint32_t)p->box.offset.x > UINT32_MAX / 4 ||
        !p->box.extent.width || p->box.extent.width > UINT32_MAX / 4) return 0;
    uint32_t width = (uint32_t)p->authored.d.width >> p->sub.baseMipLevel;
    uint32_t height = (uint32_t)p->authored.d.height >> p->sub.baseMipLevel;
    if (p->native_extent.width != (width ? width : 1) || p->native_extent.height != (height ? height : 1)) return 0;
    return !nvn_texels_box_ranges(&p->authored.d, p->sub.baseMipLevel, p->sub.baseArrayLayer,
        (uint32_t)p->box.offset.x * 4, p->box.offset.y, 0, p->box.extent.width * 4, p->box.extent.height,
        depth_audit_span, out) && !out->invalid && out->count;
}

static uint64_t depth_audit_intersection(const DepthAuditOperand *sample, const DepthAuditOperand *target,
                                         unsigned *proved) {
    *proved = 0;
    if (!sample->map_method || !target->map_method) return 0;
    if (!rc_range_overlap(sample->map.range, target->map.range)) { *proved = 1; return 0; }
    DepthAuditSpans a, b;
    if (!depth_audit_project(sample, &a) || !depth_audit_project(target, &b)) return 0;
    uint64_t bytes = 0;
    for (uint32_t i = 0, j = 0; i < a.count && j < b.count;) {
        RcSourceRange x = a.spans[i], y = b.spans[j];
        uint64_t xe = x.offset + x.size, ye = y.offset + y.size;
        uint64_t first = x.offset > y.offset ? x.offset : y.offset;
        uint64_t end = xe < ye ? xe : ye;
        if (first < end) bytes += end - first;
        if (xe <= ye) i++;
        if (ye <= xe) j++;
    }
    *proved = 1;
    return bytes;
}

static int depth_audit_watch_relevant(const DepthAuditWatch *watch, RcRegistryPosition cut, unsigned kind,
                                      VkImage image, RcSourceRange guest) {
    if ((watch->later & kind) || rc_registry_position_compare(watch->cut, cut) >= 0) return 0;
    return image == watch->side[0].image || image == watch->side[1].image ||
        rc_range_overlap(watch->side[0].guest, guest) || rc_range_overlap(watch->side[1].guest, guest);
}

static void depth_audit_follow_locked(RcRegistryPosition cut, unsigned kind, const char *label,
                                     const DepthAuditOperand *operand, int qualified, int whole) {
    RcSourceRange guest = depth_audit_guest(&operand->authored);
    for (unsigned i = 0; i < depth_audit_count; ++i) {
        DepthAuditWatch *watch = &depth_audit_watches[i];
        if (!depth_audit_watch_relevant(watch, cut, kind, operand->image, guest)) continue;
        unsigned same = 0, mapped = 0, identical_mapping = 0;
        for (unsigned side = 0; side < 2; ++side) {
            if (operand->image == watch->side[side].image && operand->fact.birth &&
                operand->fact.birth == watch->side[side].birth) same |= 1u << side;
            if (operand->map_method && rc_range_overlap(watch->side[side].map.range, operand->map.range)) {
                mapped |= 1u << side;
                if (watch->side[side].map.mapping == operand->map.mapping) identical_mapping |= 1u << side;
            }
        }
        // The raw guest address also identifies apparent reuses. Consume the slot only for a joined event.
        if (!same && !mapped && (watch->later & (kind << 8))) continue;
        watch->later |= same || mapped ? kind : kind << 8;
        rt_log("resource-core d32-alias later witness=%u scene=%llu ordinal=%llu kind=%s physical_same=%u "
               "backing_overlap=%u mapping_same=%u qualified=%d whole=%d",
            i + 1, (unsigned long long)cut.scene, (unsigned long long)cut.ordinal, label, same, mapped,
            identical_mapping, qualified, whole);
        depth_audit_log_operand(i + 1, label, operand);
    }
}

static int depth_audit_possible(const VkExec *ex) {
    if (!ex->in_pass || ex->tonemap_extent.width || vk_dlaa_swap_img || ex->dc->mo_ovr_on ||
        !vk_depth_audit_on() || frame_step_world_us() < 0) return 0;
    return (ex->depth.format == VK_FORMAT_D32_SFLOAT && ex->target_binding_mask & 0x100) ||
        __atomic_load_n(&depth_audit_count, __ATOMIC_RELAXED);
}

static int depth_audit_writable(const VkExec *ex) {
    // D32 has no stencil aspect. A pipeline's stencil enable cannot write this attachment.
    return ex->dc->B.st.ds.dt && ex->dc->B.st.ds.dw;
}

static void depth_audit_note_locked(const VkExec *ex, const VkPipeBinding *b, uint32_t member, uint64_t handle,
                                     VkImage image, const VkDescriptorImageInfo *descriptor) {
    DepthAuditDraw *draw = &ex->dc->depth_audit;
    if (!ex->dc->depth_audit_active || (draw->cut.scene && !draw->follow_only) || !handle || !image ||
        !descriptor->imageView || b->kind != GFX_RES_TEX || !b->res || b->res->pool ||
        (b->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE && b->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)) return;
    RcRegistryPosition cut = vk_exec_resource_position();
    if (!rc_registry_position_valid(cut)) return;
    tex_t authored;
    uint64_t registration;
    VkExtent2D native_extent = {0};
    if (!vk_texture_depth_audit_slot_locked(NVN_HANDLE_TEX(handle), image, &authored, &registration, &native_extent)) return;
    RcSourceRange guest = depth_audit_guest(&authored);
    const VkExecTarget *target = &ex->depth;
    unsigned writable = depth_audit_writable(ex);
    const int pair = depth_audit_counts[writable] < 2 && depth_audit_last_scene[writable] != cut.scene &&
        (ex->target_binding_mask & 0x100) && target->format == VK_FORMAT_D32_SFLOAT && target->tex &&
        target->image && target->image != image && rc_range_overlap(guest, depth_audit_guest(target->tex));
    if (!pair && draw->cut.scene) return;
    if (!pair) {
        unsigned i = 0;
        while (i < depth_audit_count && !depth_audit_watch_relevant(&depth_audit_watches[i], cut,
            DEPTH_LATER_SAMPLE, image, guest)) i++;
        if (i == depth_audit_count) return;
    }

    // Read the key for the already selected view. The descriptor memo and the fresh binder use the same cache.
    const ViewNode *node = nvn_hm_get(&views_by_image, &image);
    for (unsigned i = 0; node && i < 16 && node->view != descriptor->imageView; i++) node = node->next;
    if (!node || node->view != descriptor->imageView || node->k.format != VK_FORMAT_D32_SFLOAT ||
        node->k.aspect != VK_IMAGE_ASPECT_DEPTH_BIT) return;
    const ViewKey *key = &node->k;
    *draw = (DepthAuditDraw){.cut = cut, .handle = handle, .registration = registration,
        .stage = b->stage, .set = b->set, .binding = b->binding, .member = member, .follow_only = !pair};
    draw->sample = (DepthAuditOperand){.authored = authored, .image = image, .view = descriptor->imageView,
        .format = key->format, .layout = descriptor->imageLayout,
        .sub = {key->aspect, key->level0, key->levels, key->layer0, key->layers}};
    const struct PlaneSample *plane = &ex->dc->plane_sample;
    if (!native_extent.width && plane->view == descriptor->imageView && plane->plane.recipe.image == image)
        native_extent = (VkExtent2D){plane->plane.recipe.width, plane->plane.recipe.height};
    draw->sample.origin_known = native_extent.width && native_extent.height;
    if (key->level0 < 32 && authored.d.width > 0 && authored.d.height > 0) {
        const uint32_t width = (uint32_t)authored.d.width >> key->level0;
        const uint32_t height = (uint32_t)authored.d.height >> key->level0;
        draw->sample.box.extent = (VkExtent2D){width ? width : 1, height ? height : 1};
        if (native_extent.width && native_extent.height) {
            const uint32_t nw = native_extent.width >> key->level0, nh = native_extent.height >> key->level0;
            draw->sample.native_extent = (VkExtent2D){nw ? nw : 1, nh ? nh : 1};
        }
    }
    depth_audit_facts(ex, cut, &draw->sample);
    if (!pair) return;

    const VkDepthAuditAttachment pass = depth_audit_pass.exec == ex && depth_audit_pass.serial == ex->pass_serial ?
        depth_audit_pass.pass : (VkDepthAuditAttachment){0};
    draw->attachment = (DepthAuditOperand){.authored = *target->tex, .image = target->image, .view = pass.view,
        .origin_known = 1,
        .format = target->format, .layout = pass.layout, .sub = {target->aspect, target->level, 1,
                                                               target->base_layer, target->layers},
        .native_extent = {target->width, target->height},
        .box = pass.view ? pass.render : (VkRect2D){{0, 0}, {ex->pass_w, ex->pass_h}}};
    depth_audit_facts(ex, cut, &draw->attachment);
}

static void depth_audit_note(const VkExec *ex, const VkPipeBinding *b, uint32_t member, uint64_t handle,
                             VkImage image, const VkDescriptorImageInfo *descriptor) {
    if (!ex->dc->depth_audit_active) return;
    vk_texture_lock();
    depth_audit_note_locked(ex, b, member, handle, image, descriptor);
    vk_texture_unlock();
}

static void depth_audit_draw_issued(const VkExec *ex, uint32_t actual_writes) {
    DepthAuditDraw *draw = &ex->dc->depth_audit;
    RcRegistryPosition cut = vk_exec_resource_position();
    if (!ex->dc->depth_audit_active || !draw->cut.scene || rc_registry_position_compare(draw->cut, cut)) return;
    vk_texture_lock();
    depth_audit_follow_locked(cut, DEPTH_LATER_SAMPLE, "sample", &draw->sample, -1, -1);
    if (draw->follow_only) goto done;
    unsigned write = (actual_writes & 0x100) != 0 && depth_audit_writable(ex);
    if (depth_audit_counts[write] == 2 || depth_audit_last_scene[write] == cut.scene) goto done;
    depth_audit_counts[write]++;
    depth_audit_last_scene[write] = cut.scene;
    unsigned index = depth_audit_count;
    DepthAuditWatch *watch = &depth_audit_watches[index];
    watch->cut = cut;
    const DepthAuditOperand *operands[] = {&draw->sample, &draw->attachment};
    for (unsigned i = 0; i < 2; ++i) {
        watch->side[i].image = operands[i]->image;
        watch->side[i].birth = operands[i]->fact.birth;
        watch->side[i].map = operands[i]->map;
        watch->side[i].guest = depth_audit_guest(&operands[i]->authored);
    }
    __atomic_store_n(&depth_audit_count, index + 1, __ATOMIC_RELAXED);
    VkTransferPlaneFact post = {0};
    RcRegistryPosition after = {cut.scene, cut.ordinal + 2};
    if (write && after.ordinal > cut.ordinal)
        vk_texture_transfer_fact(draw->attachment.image, after, ex->fence, &post);
    int qualified_write = post.physical_version && post.physical_output.scene == cut.scene &&
        post.physical_output.ordinal == (cut.ordinal | 1);
    VkRect2D scissor = vk_exec_scissor(ex);
    const int pass_known = depth_audit_pass.exec == ex && depth_audit_pass.serial == ex->pass_serial &&
        depth_audit_pass.pass.view == draw->attachment.view && draw->attachment.view;
    unsigned geometry_proved;
    const uint64_t geometry = depth_audit_intersection(&draw->sample, &draw->attachment, &geometry_proved);
    const VkTransferPlaneFact *sample = &draw->sample.fact, *attachment = &draw->attachment.fact;
    const int physical_known = sample->memory && attachment->memory && sample->size && attachment->size;
    const int physical = physical_known && sample->memory == attachment->memory &&
        rc_range_overlap((RcSourceRange){1, sample->offset, sample->size}, (RcSourceRange){1, attachment->offset, attachment->size});
    rt_log("resource-core d32-alias pair witness=%u scene=%llu ordinal=%llu part=%llu command=%#llx "
           "stage=%u set=%u binding=%u member=%u "
           "handle=%#llx registration=%llu selected_depth_write=%u qualified_write=%u coverage=%s "
           "pass_known=%d load=%d store=%d scissor=%d,%d,%u,%u logical_geometry_known=%u logical_bytes=%llu "
           "physical_known=%d physical_overlap=%d held_sample=%llu held_attachment=%llu",
        index + 1, (unsigned long long)cut.scene, (unsigned long long)cut.ordinal,
        (unsigned long long)vk_texture_depth_audit_part_locked(ex->fence),
        (unsigned long long)vk_exec_recording_command(), draw->stage, draw->set,
        draw->binding, draw->member, (unsigned long long)draw->handle, (unsigned long long)draw->registration,
        write, qualified_write, write ? "raster-unknown" : "none", pass_known,
        pass_known ? (int)depth_audit_pass.pass.load : -1, pass_known ? (int)depth_audit_pass.pass.store : -1,
        scissor.offset.x, scissor.offset.y, scissor.extent.width, scissor.extent.height, geometry_proved,
        (unsigned long long)geometry, physical_known, physical,
        (unsigned long long)draw->held_owners[0], (unsigned long long)draw->held_owners[1]);
    depth_audit_log_operand(index + 1, "sample", &draw->sample);
    depth_audit_log_operand(index + 1, "attachment", &draw->attachment);
done:
    vk_texture_unlock();
    draw->cut = (RcRegistryPosition){0};
}

void vk_depth_audit_later(const VkExec *ex, const char *kind, const tex_t *texture, VkImage image, VkImageView view,
                         VkFormat format, VkImageLayout layout, VkImageSubresourceRange sub, VkRect2D box,
                         VkExtent2D native_extent, int qualified, int whole) {
    if (format != VK_FORMAT_D32_SFLOAT || !texture || !image || !vk_depth_audit_on() ||
        !__atomic_load_n(&depth_audit_count, __ATOMIC_RELAXED)) return;
    unsigned code = !strcmp(kind, "load") ? DEPTH_LATER_LOAD : !strcmp(kind, "t2t") ? DEPTH_LATER_T2T :
        !strcmp(kind, "t2b") ? DEPTH_LATER_T2B : DEPTH_LATER_CLEAR;
    RcRegistryPosition cut = vk_exec_resource_position();
    if (!rc_registry_position_valid(cut)) return;
    vk_texture_lock();
    for (unsigned i = 0; i < depth_audit_count; ++i) {
        if (!depth_audit_watch_relevant(&depth_audit_watches[i], cut, code, image, depth_audit_guest(texture))) continue;
        DepthAuditOperand read = {.authored = *texture, .image = image, .view = view,
            .format = format, .layout = layout, .sub = sub, .box = box, .native_extent = native_extent, .origin_known = 1};
        depth_audit_facts(ex, cut, &read);
        depth_audit_follow_locked(cut, code, kind, &read, qualified, whole);
        break;
    }
    vk_texture_unlock();
}
