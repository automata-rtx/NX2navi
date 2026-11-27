// One original operation owns each resolved input until recording completes or is abandoned.
// The actual command-buffer part keeps the same native allocation while its descriptors are reusable.
static void resolved_inputs_release(EffectDeclaration *effect) {
    for (uint32_t i = 0; i < effect->resolved_count; ++i) {
        const VkRegularDeviceRead *read = &effect->resolved[i].read;
        vk_regular_device_owner_release(read->owner, read->storage_kind);
    }
    free(effect->resolved);
    free(effect->buffer_pointers);
}

static int resolved_descriptor_role(VkRegularDeviceRole role) {
    return role == REGULAR_DEVICE_UNIFORM || role == REGULAR_DEVICE_READONLY_STORAGE;
}

static ResolvedBufferInput *resolved_input_find(VkExec *ex, uint64_t address, uint64_t size,
                                                 uint64_t align, uint64_t maximum, VkRegularDeviceRole role) {
    EffectDeclaration *effect = effect_current;
    if (!effect || ex->dc->mo_ovr_on || ex->dc->sf_mvprev ||
        effect->program != ex->prog || effect->position.scene != ex->fence) return NULL;
    for (uint32_t i = 0; i < effect->resolved_count; ++i) {
        ResolvedBufferInput *input = &effect->resolved[i];
        if (input->role == role && (!resolved_descriptor_role(role) ||
            (input->binding == ex->dc->resolved_descriptor_binding && input->set == ex->dc->resolved_descriptor_set)) &&
            input->read.address == address && input->requested == size &&
            input->alignment == align && input->maximum == maximum) return input;
    }
    return NULL;
}

static void resolved_input_bind(ResolvedBufferInput *input) {
    VkRegularDeviceRead *read = &input->read;
    if (input->part && input->part == vk_regular_buffer_current_part(read->at.scene)) return;
    input->part = vk_regular_buffer_execute_use(read->owner, read->storage_kind, read->descriptor.buffer);
}

static int resolved_input_reuse(VkExec *ex, uint64_t address, uint64_t size, uint64_t align,
                                uint64_t maximum, VkRegularDeviceRole role, VkDescriptorBufferInfo *out) {
    ResolvedBufferInput *input = resolved_input_find(ex, address, size, align, maximum, role);
    if (!input) return 0;
    resolved_input_bind(input);
    *out = input->read.descriptor;
    return 1;
}

static int resolved_trace_enabled(void);

static void resolved_input_capture(VkExec *ex, uint64_t address, uint64_t size, uint64_t align,
                                    uint64_t maximum, uint64_t actual, const VkMemSpan *span,
                                    VkRegularDeviceRole role) {
    EffectDeclaration *effect = effect_current;
    if (!effect || ex->dc->mo_ovr_on || ex->dc->sf_mvprev || effect->program != ex->prog ||
        effect->position.scene != ex->fence) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    if (!rc_registry_position_valid(at) || at.scene != effect->position.scene ||
        at.ordinal + 1 != effect->position.ordinal) return;

    VkRegularDeviceRead read;
    if (!regular_device_prepare_binding(address, actual, span, at, resolved_trace_enabled(), &read)) return;
    if (effect->resolved_count == effect->resolved_capacity) {
        uint32_t cap = effect->resolved_capacity ? 2 * effect->resolved_capacity : 8;
        if (cap <= effect->resolved_capacity || cap > MAX_DESC) {
            vk_regular_device_owner_release(read.owner, read.storage_kind);
            return;
        }
        void *next = realloc(effect->resolved, cap * sizeof *effect->resolved);
        if (!next) {
            vk_regular_device_owner_release(read.owner, read.storage_kind);
            return;
        }
        effect->resolved = next;
        effect->resolved_capacity = cap;
    }
    read.program = effect->program_serial;
    if (role == REGULAR_DEVICE_READONLY_STORAGE && ex->dc->resolved_pointer_source.kind == BUFFER_SELECTOR_HOST)
        read.ordered_result = 0;
    ResolvedBufferInput *input = &effect->resolved[effect->resolved_count++];
    *input = (ResolvedBufferInput){.read = read, .span = *span, .requested = size, .alignment = align,
        .maximum = maximum, .role = role,
        .set = resolved_descriptor_role(role) ? ex->dc->resolved_descriptor_set : 0,
        .binding = resolved_descriptor_role(role) ? ex->dc->resolved_descriptor_binding : 0,
        .source = role == REGULAR_DEVICE_READONLY_STORAGE ?
            ex->dc->resolved_pointer_source : (BufferPointerRead){0}};
    resolved_input_bind(input);
}

static int resolved_trace_enabled(void) {
    static int enabled;
    int mode = __atomic_load_n(&enabled, __ATOMIC_RELAXED);
    if (!mode) {
        mode = rt_knob("RESOLVED_BUFFER_TRACE", "0") ? 2 : 1;
        __atomic_store_n(&enabled, mode, __ATOMIC_RELAXED);
    }
    return mode == 2;
}

// A cache hit means the descriptor and its physical part custody are still live. Keep a bounded metadata sample
// for this actual packet so diagnostics can distinguish a no-write Vk descriptor reuse from a new source decision.
static void resolved_trace_store(VkExec *ex) {
    if (!resolved_trace_enabled()) return;
    DrawCtx *const cx = ex->dc;
    cx->resolved_trace_count = 0;
    const EffectDeclaration *effect = effect_current;
    if (!effect || effect->program != ex->prog || !effect->resolved_count) return;
    const uint64_t part = vk_regular_buffer_current_part(effect->position.scene);
    cx->resolved_trace_part = part;
    for (uint32_t i = 0; part && i < effect->resolved_count &&
         cx->resolved_trace_count < sizeof cx->resolved_trace_packet / sizeof cx->resolved_trace_packet[0]; ++i) {
        const ResolvedBufferInput *input = &effect->resolved[i];
        if (input->part == part) cx->resolved_trace_packet[cx->resolved_trace_count++] = *input;
    }
}

static void resolved_trace_issued(const ResolvedBufferInput *input, unsigned world, int reused) {
    const VkRegularDeviceRead *read = &input->read;
    static unsigned rows[2][REGULAR_DEVICE_ROLE_COUNT][5][2][2];
    static const char *const names[] = {"none", "inline-command", "legacy-host", "captured", "verified-host"};
    const unsigned format32 = input->role == REGULAR_DEVICE_INDEX && input->alignment == 4;
    if (__atomic_fetch_add(&rows[world][input->role][input->source.kind][format32][reused], 1, __ATOMIC_RELAXED) >= 8) return;
    rt_log("resolved-buffer: issued role=%s world=%u program=%llu scene=%llu ordinal=%llu part=%llu "
               "carrier=%s authority=%s address=%#llx offset=%llu range=%llu "
               "selector=%s selector_address=%#llx selector_offset=%llu mapping=%llu allocation=%llu incarnation=%llu "
               "set=%u binding=%u index_bytes=%llu selector_mapping=%llu selector_authority=%llu reused=%d",
            regular_device_role_name(input->role), world, (unsigned long long)read->program,
            (unsigned long long)read->at.scene, (unsigned long long)read->at.ordinal, (unsigned long long)input->part,
            regular_device_carrier(read->storage_kind), read->ordered_result ? "ordered-result" : "physical",
            (unsigned long long)read->address, (unsigned long long)read->descriptor.offset,
            (unsigned long long)read->descriptor.range, names[input->source.kind],
            (unsigned long long)input->source.address, (unsigned long long)input->source.offset,
            (unsigned long long)read->interval.mapping, (unsigned long long)read->allocation,
            (unsigned long long)read->incarnation, input->set, input->binding,
            (unsigned long long)(input->role == REGULAR_DEVICE_INDEX ? input->alignment : 0),
            (unsigned long long)input->source.mapping, (unsigned long long)input->source.authority, reused);
}

static void resolved_inputs_issued(VkExec *ex) {
    const EffectDeclaration *effect = effect_current;
    if (!effect || effect->program != ex->prog || (!effect->resolved_count && !effect->reused_resolved_packet)) return;
    const int trace = resolved_trace_enabled();
    if (!trace && !effect->resolved_count) return;
    const unsigned world = trace && frame_step_world_us() >= 0;
    const uint64_t part = vk_regular_buffer_current_part(effect->position.scene);
    for (uint32_t i = 0; part && i < effect->resolved_count; ++i) {
        const ResolvedBufferInput *input = &effect->resolved[i];
        if (input->part != part) continue;
        regular_device_note_bound(&input->read, input->role, input->binding, part);
        if (trace) resolved_trace_issued(input, world,
            resolved_descriptor_role(input->role) && !!(effect->reused_buffer_sets & (1u << input->set)));
    }
    DrawCtx *const cx = ex->dc;
    if (!trace || !effect->reused_resolved_packet || !part || cx->resolved_trace_part != part) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    for (uint32_t i = 0; i < cx->resolved_trace_count; ++i) {
        ResolvedBufferInput input = cx->resolved_trace_packet[i];
        if (input.source.kind != BUFFER_SELECTOR_NONE) {
            const BufferPointerRead *current = NULL;
            for (uint32_t j = 0; j < effect->buffer_pointer_count; ++j) {
                const BufferPointerRead *selector = &effect->buffer_pointers[j].read;
                if (selector->address == input.source.address && selector->offset == input.source.offset &&
                    selector->value == input.source.value) {
                    current = selector;
                    break;
                }
            }
            if (!current) continue;
            input.source = *current;
        }
        input.read.at = at;
        input.read.ordered_result = 0;
        resolved_trace_issued(&input, world, 1);
    }
}

