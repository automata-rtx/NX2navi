typedef struct {
    RcRegistryWriterKind kind;
    uint64_t address, bytes, image;
} PhysicalWriterMember;

typedef struct {
    const EffectDeclaration *declaration;
    const PhysicalWriterMember *members;
    uint32_t count;
} PhysicalWriterInventory;

static int writer_range_contains(uint64_t outer, uint64_t bytes, uint64_t inner, uint64_t size) {
    return bytes && size && inner >= outer && inner - outer < bytes && size <= bytes - (inner - outer);
}

static int physical_writer_claim(const void *opaque, RcRegistryWriterKind kind, RcInterval effect, uint64_t image) {
    const PhysicalWriterInventory *inventory = opaque;
    const EffectDeclaration *d = inventory->declaration;
    if (kind == RC_REGISTRY_BUFFER)
        for (uint32_t i = 0; i < d->gpa_count; ++i) {
            const VkGpaEffectRange *range = &d->gpa_effects[i];
            if (writer_range_contains(range->addr, range->size, effect.address, effect.range.size)) return 1;
        }
    for (uint32_t i = 0; i < inventory->count; ++i) {
        const PhysicalWriterMember *member = &inventory->members[i];
        if (kind == member->kind && (!image || member->image == image) &&
            writer_range_contains(member->address, member->bytes, effect.address, effect.range.size)) return 1;
    }
    return 0;
}

static int same_packed_storage(VkDescriptorBufferInfo a, VkDescriptorBufferInfo b) {
    return a.buffer == b.buffer && a.offset == b.offset && a.range == b.range && a.range &&
        a.range != VK_WHOLE_SIZE;
}

static void physical_writer_refuse(EffectDeclaration *d, VkWriterScopeGate gate, const VkPipeBinding *binding) {
    if (d->writer_scope_gate) return;
    d->writer_scope_gate = (uint8_t)gate;
    if (binding) {
        d->writer_scope_has_binding = 1;
        d->writer_scope_set = binding->set;
        d->writer_scope_binding = binding->binding;
    }
}

static void physical_writer_trace(const EffectDeclaration *d, const char *reason, uint32_t buffer_count,
                                  uint32_t image_count, uint32_t native_count, int attached) {
    if (!rt_knob("EFFECT_ORIGIN_TRACE", "0")) return;
    static unsigned reports[2][2];
    const unsigned world = frame_step_world_us() >= 0;
    if (__atomic_fetch_add(&reports[world][attached], 1, __ATOMIC_RELAXED) < 14)
        rt_log("resource-core opaque-origin writer-set world=%u scene=%llu ordinal=%llu part=%llu "
               "opcode=%u program=%llu state=%s buffers=%u images=%u gpa_ranges=%u native_ranges=%u attached=%d",
               world, (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
               (unsigned long long)d->physical_writer_part, d->opcode, (unsigned long long)d->program_serial,
               reason, buffer_count, image_count, d->gpa_count, native_count, attached);
}

// Use the selected descriptor carriers and their writeback paths. Indirect dispatch also writes
// the group counts to its private constants. A finite GPA table covers only its own stores.
static void physical_writer_dispatch_issued(VkExec *ex, const VkPipeInfo *info, const GfxShader *shader,
                                            int other_writes, const VkGpaNativeRange *scratch_write) {
    EffectDeclaration *d = effect_current;
    if (!d || (d->opcode != OP_DISPATCH && d->opcode != OP_DISPATCH_IND) ||
        d->physical_writes || !resource_effects_is_opaque(d->commands))
        return;
    if (shader) fallback_writer_shader(d, NVN_STAGE_CS, shader, VK_FALLBACK_SHADER_BOUND, 4);
    if (d->fallback || d->gpa_unknown || !d->companion_writes) {
        physical_writer_refuse(d, d->fallback ? VK_WRITER_GATE_COMPATIBILITY :
            d->gpa_unknown ? VK_WRITER_GATE_UNKNOWN_INVENTORY : VK_WRITER_GATE_NO_COMPANION, NULL);
        return;
    }
    const unsigned writes = gfx_shader_guest_writes(shader);
    const int uses_gpa = !!(writes & RC_EFFECT_WRITES_GPA);
    if (uses_gpa ? (d->opcode != OP_DISPATCH || !d->gpa_recorded || !d->gpa_count) :
                   (d->gpa_count || d->gpa_recorded || writes != RC_EFFECT_WRITES_BUFFER)) {
        physical_writer_refuse(d, uses_gpa ? VK_WRITER_GATE_GPA : VK_WRITER_GATE_WRITE_CLASS, NULL);
        return;
    }
    const ResourceNativeEmission emission = resource_effects_native_emission(d->commands);
    if (emission.untracked || emission.mixed || emission.emissions != 1 ||
        (uses_gpa && emission.recording.part != d->gpa_binding_part) || !emission.recording.part ||
        emission.recording.command != (uint64_t)(uintptr_t)ex->cb ||
        emission.epoch != vk_sync_graphics_queue_epoch()) {
        physical_writer_refuse(d, VK_WRITER_GATE_EMISSION, NULL);
        return;
    }
    d->physical_writer_part = emission.recording.part;
    const VkGpaNativeFootprint *base = uses_gpa ? vk_gpa_write_footprint(d->gpa) : NULL;
    EffectInputCapture *original = effect_capture_for_shader(ex, NVN_STAGE_CS);
    uint32_t buffers = 0, images = 0;
    // Complete original reflection must describe the actual pipeline. A pending helper may introduce
    // a write outside these descriptors, and pooled writable storage lacks a complete dynamic view set.
    VkWriterScopeGate failure = other_writes ? VK_WRITER_GATE_HELPER :
        (uses_gpa && (!base || !original || !original->narrowed)) ? VK_WRITER_GATE_GPA_CAPTURE :
        (!original || original->shader != shader) ? VK_WRITER_GATE_ORIGINAL_SHADER : info->pool ? VK_WRITER_GATE_POOL :
        !gfx_shader_write_inventory_complete(shader) ? VK_WRITER_GATE_INVENTORY :
        ex->in_pass ? VK_WRITER_GATE_PASS : VK_WRITER_GATE_NONE;
    if (failure) {
        physical_writer_refuse(d, failure, NULL);
        physical_writer_trace(d, writer_gate_names[failure], 0, 0, 0, 0);
        return;
    }
    VkGpaNativeRange ranges[MAX_BINDINGS * 2 + 1];
    PhysicalWriterMember members[MAX_BINDINGS];
    uint32_t n = 0, count = 0, gpa_bindings = 0;
    if (scratch_write) ranges[n++] = *scratch_write;
    const VkPipeBinding *failed_binding = NULL;
    for (uint32_t i = 0, nd = 0; !failure && i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];
        failed_binding = b;
        const GfxShaderRes *r = b->res;
        const uint32_t width = b->count ? b->count : 1;
        const uint32_t at = nd;
        if (width > MAX_DESC - nd) { failure = VK_WRITER_GATE_DESC_COUNT; break; }
        nd += width;
        const int buffer_write = b->kind == GFX_RES_SSBO && (r->flags & 1);
        const int image_write = b->kind == GFX_RES_IMG && (r->flags & 4);
        if (!buffer_write && !image_write) continue;
        if (width != 1 || r->pool || b->stage != GFX_STAGE_CS) { failure = VK_WRITER_GATE_DESC_SHAPE; break; }
        const VkDescSlot *binding = &ex->dc->bind_d[at];
        if (buffer_write && r->cbuf_slot == VK_GPA_CB_SLOT) {
            if (!uses_gpa || !same_packed_storage(binding->buffer, d->gpa_binding_descriptor) || gpa_bindings++)
                failure = VK_WRITER_GATE_TABLE;
        } else if (buffer_write && b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            EffectStorageCapture *selected = effect_storage_find(original, b->set, b->binding);
            uint32_t added = 0;
            uint64_t rounded;
            uint64_t bytes = selected ? selected->authority_size : 0;
            if (!uses_gpa && selected && !effect_storage_whole(selected, &bytes)) {
                failure = VK_WRITER_GATE_BUFFER_RANGE;
                break;
            }
            if (!selected || !selected->written) failure = VK_WRITER_GATE_MISSING_BUFFER;
            else if (!same_packed_storage(binding->buffer, selected->descriptor) ||
                     binding->buffer.buffer != selected->span.buffer || binding->buffer.offset != selected->span.offset)
                failure = VK_WRITER_GATE_CARRIER;
            else if (bytes < binding->buffer.range || (uses_gpa && bytes > binding->buffer.range &&
                     (!effect_storage_whole(selected, &rounded) || rounded != bytes)))
                failure = VK_WRITER_GATE_AUTHORITY;
            else if (!vk_mem_physical_shader_buffer_write(&selected->span, bytes, ranges + n, &added))
                failure = VK_WRITER_GATE_PLACEMENT;
            if (failure) break;
            n += added;
            members[count++] = (PhysicalWriterMember){RC_REGISTRY_BUFFER, selected->addr, bytes, 0};
            ++buffers;
        } else if (image_write && b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && r->slot >= 0 && r->slot < 32) {
            const uint64_t handle = ex->img[NVN_STAGE_CS][r->slot];
            const EffectImageCapture *selected = effect_image_capture(r, handle);
            const VkImage image = ex->dc->bind_images[at];
            if (!selected || !selected->written || !image || image != selected->image.image ||
                !binding->image.imageView || selected->descriptor.imageView != binding->image.imageView ||
                binding->image.imageLayout != VK_IMAGE_LAYOUT_GENERAL ||
                !vk_native_physical_image_write(image, ranges + n)) {
                failure = VK_WRITER_GATE_IMAGE;
                break;
            }
            ++n;
            members[count++] = (PhysicalWriterMember){RC_REGISTRY_IMAGE, selected->image.addr, selected->size,
                                                       (uint64_t)(uintptr_t)image};
            ++images;
        } else failure = VK_WRITER_GATE_KIND;
    }
    if (!failure && (gpa_bindings != (uint32_t)uses_gpa || !count ||
        !resource_effects_match_reflected_writes(physical_writer_claim,
            &(PhysicalWriterInventory){d, members, count}))) {
        failure = VK_WRITER_GATE_CLAIMS;
        failed_binding = NULL;
    }
    if (failure) {
        physical_writer_refuse(d, failure, failed_binding);
        physical_writer_trace(d, writer_gate_names[failure], buffers, images, n, 0);
        return;
    }
    d->physical_writes = vk_gpa_footprint_union(base, ranges, n);
    d->physical_buffer_members = buffers;
    d->physical_image_members = images;
    if (!d->physical_writes) {
        physical_writer_refuse(d, VK_WRITER_GATE_ALLOC, NULL);
        physical_writer_trace(d, writer_gate_names[VK_WRITER_GATE_ALLOC], buffers, images, n, 0);
    }
}

static int attach_reflected_writer_scope(EffectDeclaration *d) {
    const VkGpaNativeFootprint *scope = d->physical_writes;
    const RcRegistryResult status = resource_effects_attach_reflected_physical((RcRegistryPhysicalWriter){
        .owner = (void *)scope, .disjoint = gpa_effect_disjoint, .release = gpa_effect_proof_release,
        .count = gpa_effect_proof_count, .range = gpa_effect_proof_range});
    physical_writer_trace(d, status == RC_REGISTRY_OK ? "recorded" : "scope-refused",
        d->physical_buffer_members, d->physical_image_members, vk_gpa_footprint_count(scope),
        status == RC_REGISTRY_OK);
    if (status == RC_REGISTRY_OK) d->physical_writes = NULL; // The exact opaque writer now owns it.
    else physical_writer_refuse(d, VK_WRITER_GATE_ATTACH, NULL);
    return status == RC_REGISTRY_OK;
}
