from difflib import unified_diff
from pathlib import Path

root = Path.cwd()
private = root / "build" / "private-ordered-buffer-transfer-migration"
patches = []

def edit_file(name, edit):
    before = (root / name).read_bytes().decode("utf-8")
    after = edit(before.replace("\r\n", "\n"))
    if "\r\n" in before:
        assert before.count("\n") == before.count("\r\n"), name
        after = after.replace("\n", "\r\n")
    assert before != after, name
    target = private / name
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(after.encode("utf-8"))
    patches.extend(unified_diff(before.splitlines(True), after.splitlines(True),
                                fromfile="a/" + name, tofile="b/" + name))

def one(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)

def cut(text, beginning, end):
    start = text.index(beginning)
    finish = text.index(end, start)
    return text[:start] + text[finish:]

def xfer(text):
    text = one(text, """typedef struct {
    uint64_t addr, size, fence;
    int back, gpu_only, cpu_visible;
    RcRegistryWrite authority;
    ResourceHostWrite host;
    void *provider;
    VkBuffer buffer;
} Range;   // back: written into a VRAM mirror (vk_mem_mirrored)
""", """typedef struct {
    uint64_t addr, size;
    int back, gpu_only;
    void *provider;
    VkBuffer buffer;
} Range;   // back: written into a VRAM mirror (vk_mem_mirrored)
""")
    text = cut(text, "    resource_host_write_dispose(&r->host, r->fence,", "    if (!r->gpu_only) vk_mem_buffer_write_completed")
    text = one(text, """static void guest_written_cancel(void *arg, int may_have_executed) {
    Range *r = arg;
    resource_host_write_dispose(&r->host, 0, may_have_executed, 0);
    if (r->authority.id) rc_registry_write_abandon(rc_registry_runtime(), r->authority, may_have_executed);
""", """static void guest_written_cancel(void *arg, int may_have_executed) {
    (void)may_have_executed;
    Range *r = arg;
""")
    text = cut(text, "// Reserve exact resolved destination segments before recording the command.", "typedef struct {\n    MemBackingCapture *mapping;")
    text = one(text, "enum { BUFFER_TRANSFER_COMPLETE, BUFFER_TRANSFER_HOLE, BUFFER_TRANSFER_OVERLAP };",
        "enum { BUFFER_TRANSFER_COMPLETE, BUFFER_TRANSFER_HOLE, BUFFER_TRANSFER_OVERLAP, BUFFER_TRANSFER_UNALIGNED };")
    text = one(text, "    uint64_t src, dst, size, missing_address;\n    uint32_t opcode, value;",
        "    uint64_t src, dst, size, missing_address;\n    RcRegistryPosition read;\n    uint32_t opcode, value;")
    text = one(text, """        result = leg->src ? vk_mem_span_native_input(leg->src, left, 1, &leg->source, &leg->source_hold) :
                 RC_REGISTRY_UNSUPPORTED;""", """        // Copies and fills use an installed mirror or retain the current import through this scene.
        // This path never initiates optional mirror creation.
        result = leg->src ? vk_mem_span_prepare_native_input(leg->src, left, 1, VK_MEM_MIRROR_IMPORT,
            &leg->source, &leg->source_hold) : RC_REGISTRY_UNSUPPORTED;""")
    text = one(text, """    result = leg->dst ? vk_mem_span_native_input(leg->dst, left, 1, &leg->destination, &leg->destination_hold) :
             RC_REGISTRY_UNSUPPORTED;""", """    result = leg->dst ? vk_mem_span_prepare_native_input(leg->dst, left, 1, VK_MEM_MIRROR_IMPORT,
        &leg->destination, &leg->destination_hold) : RC_REGISTRY_UNSUPPORTED;""")
    text = one(text, """RcRegistryResult vk_exec_buffer_transfer_prepare(uint32_t opcode, const void *payload, VkExecBufferTransfer **out) {
    if (!out || *out || !payload) return RC_REGISTRY_INVALID;""", """RcRegistryResult vk_exec_buffer_transfer_prepare(uint32_t opcode, const void *payload, RcRegistryPosition read,
                                                 VkExecBufferTransfer **out) {
    if (!out || *out || !payload || !read.scene || read.ordinal < 2 || (read.ordinal & 1))
        return RC_REGISTRY_INVALID;""")
    text = one(text, """        dst = op->addr; size = op->size; value = op->value;
        if ((dst | size) & 3) return RC_REGISTRY_UNSUPPORTED;
    } else return RC_REGISTRY_INVALID;
    if (size > UINT64_MAX - src || size > UINT64_MAX - dst) return RC_REGISTRY_UNSUPPORTED;
    VkExecBufferTransfer *transfer = calloc(1, sizeof *transfer);
    if (!transfer) return RC_REGISTRY_CAPACITY;
    *transfer = (VkExecBufferTransfer){.opcode = opcode, .src = src, .dst = dst, .size = size, .value = value};
    RcRegistryResult result = RC_REGISTRY_OK;
    uint64_t left = size;""", """        dst = op->addr; size = op->size; value = op->value;
    } else return RC_REGISTRY_INVALID;
    int unaligned = opcode == OP_CLEAR_BUF && ((dst | size) & 3);
    if (!unaligned && (size > UINT64_MAX - src || size > UINT64_MAX - dst)) return RC_REGISTRY_UNSUPPORTED;
    VkExecBufferTransfer *transfer = calloc(1, sizeof *transfer);
    if (!transfer) return RC_REGISTRY_CAPACITY;
    *transfer = (VkExecBufferTransfer){.opcode = opcode, .src = src, .dst = dst, .size = size, .value = value,
        .read = read, .stop = unaligned ? BUFFER_TRANSFER_UNALIGNED : BUFFER_TRANSFER_COMPLETE};
    RcRegistryResult result = RC_REGISTRY_OK;
    uint64_t left = unaligned ? 0 : size;""")
    text = one(text, """RcRegistryResult vk_exec_buffer_transfer_sources_prepare(VkExec *ex, VkExecBufferTransfer *transfer) {
    VkTextureAliasRead *gathers""", """RcRegistryResult vk_exec_buffer_transfer_sources_prepare(VkExec *ex, VkExecBufferTransfer *transfer) {
    if (transfer->opcode != OP_COPY_B2B || transfer->read.scene != ex->fence ||
        transfer->read.ordinal != ex->resource_op * 2) return RC_REGISTRY_STALE;
    VkTextureAliasRead *gathers""")
    text = one(text, """        RcRegistryResult result = vk_texture_alias_buffer_capture(&leg->source, leg->src, leg->size,
                                                                   &leg->source_image, &failure);""", """        RcRegistryResult result = vk_texture_alias_buffer_capture(leg->source_hold, &leg->source,
            leg->src, leg->size, &leg->source_image, &failure);""")
    text = one(text, """RcRegistryResult vk_exec_buffer_transfer_declare(const VkExecBufferTransfer *transfer, ResourceCommandEffects *effects) {
    if (!transfer->count) return RC_REGISTRY_OK;""", """RcRegistryResult vk_exec_buffer_transfer_declare(const VkExecBufferTransfer *transfer, ResourceCommandEffects *effects,
                                                 RcRegistryPosition output) {
    if (!transfer || !effects) return RC_REGISTRY_INVALID;
    if (output.scene != transfer->read.scene || output.ordinal != transfer->read.ordinal + 1) return RC_REGISTRY_STALE;
    if (!transfer->count) return RC_REGISTRY_OK;""")
    text = one(text, """    transfer->recorded = 1;
    int probe = __atomic_load_n(&buffer_transfer_probe, __ATOMIC_ACQUIRE);
    uint64_t bytes = 0, twins = 0;
    vk_gpu_gap_note(copy ? VK_GAP_COPY_B2B : VK_GAP_CLEAR_BUF, transfer->size);
""", """    transfer->recorded = 1;
    if (transfer->stop == BUFFER_TRANSFER_UNALIGNED) {
        warn_once(W_BUFFER, "buffer fill at %#llx of %llu bytes is not 4-byte aligned: skipped",
                  (unsigned long long)transfer->dst, (unsigned long long)transfer->size);
        return;
    }
    int probe = __atomic_load_n(&buffer_transfer_probe, __ATOMIC_ACQUIRE);
    uint64_t bytes = 0, twins = 0;
    vk_gpu_gap_note(copy ? VK_GAP_COPY_B2B : VK_GAP_CLEAR_BUF, transfer->size);
""")
    text = one(text, """        *write = (Range){.addr = leg->dst, .size = leg->size, .fence = ex->fence,
            .back = vk_mem_recorded_write_mirrored(&leg->destination), .gpu_only = nvn_gpu_only(leg->dst),
            .cpu_visible = vk_mem_span_input_cpu_visible(leg->destination_hold),
            .provider = vk_mem_recorded_provider_acquire(&leg->destination), .buffer = leg->destination.buffer};""", """        *write = (Range){.addr = leg->dst, .size = leg->size,
            .back = vk_mem_recorded_write_mirrored(&leg->destination), .gpu_only = nvn_gpu_only(leg->dst),
            .provider = vk_mem_recorded_provider_acquire(&leg->destination), .buffer = leg->destination.buffer};""")
    text = cut(text, "static void copy_b2b(", "// ---- texture clears")
    text = cut(text, "    case OP_COPY_B2B: {\n        if (vk_exec_recording_failed()) break;", "    case OP_COPY_B2T: copy_buffer_to_image")
    text = one(text, """    case OP_CLEAR_BUF: {
        if (vk_exec_recording_failed()) break;
        VkExecBufferTransfer *transfer = vk_exec_effects_buffer_transfer(ex, op, payload);
        if (transfer) buffer_transfer_record(ex, transfer);
        else clear_buf(ex, payload);
        break;
    }""", """    case OP_COPY_B2B: case OP_CLEAR_BUF: {
        if (vk_exec_recording_failed()) break;
        VkExecBufferTransfer *transfer = vk_exec_effects_buffer_transfer(ex, op, payload);
        if (transfer) buffer_transfer_record(ex, transfer);
        else vk_exec_required_graphics_unavailable(ex, op, "ordered buffer transfer receipt missing");
        break;
    }""")
    return cut(text, "    case OP_COPY_B2B: {\n        const p_copy_b2b *p = payload;", "    case OP_UPDATE_UB: {\n        const p_update_ub *p = payload;")

def exec_walk(text):
    start = text.index("        VkExecBufferTransfer *buffer_copy = NULL;")
    end = text.index("        VkExecBufferToTexture b2t", start)
    text = text[:start] + """        const int is_buffer_transfer = h->op == OP_COPY_B2B || h->op == OP_CLEAR_BUF;
        VkExecBufferTransfer *buffer_transfer = NULL;
        if (is_buffer_transfer) {
            size_t size = h->op == OP_COPY_B2B ? sizeof(p_copy_b2b) : sizeof(p_clear_buf);
            if (h->size < sizeof *h + size || (step && (step->ops != 1 || step->opcode != h->op)))
                rt_fatal("vk: malformed ordered buffer transfer step");
            group_drain(ex, PW_OP);
            if (vk_exec_recording_failed()) return &walk_stopped;
            image_write_input_position(ex);
            RcRegistryResult result = vk_exec_buffer_transfer_prepare(h->op, a, vk_exec_resource_position(), &buffer_transfer);
            if (result == RC_REGISTRY_OK && h->op == OP_COPY_B2B)
                result = vk_exec_buffer_transfer_sources_prepare(ex, buffer_transfer);
            if (result != RC_REGISTRY_OK || vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) {
                vk_exec_buffer_transfer_release(buffer_transfer);
                if (!vk_sync_stopping() && !vk_device_is_lost() && !vk_exec_recording_failed()) {
                    rt_log("vk: ordered buffer transfer preparation registry status %d", (int)result);
                    vk_exec_required_graphics_unavailable(ex, h->op, "ordered buffer transfer preparation unavailable");
                }
                ex->resource_op = 0;
                return &walk_stopped;
            }
            ex->resource_op = 0;
        }
""" + text[end:]
    text = one(text, """            } else if (h->op == OP_COPY_B2B) {
                resource_assign(ex, 1);
                effect = vk_exec_effects_declare_buffer_transfer(ex, a, buffer_copy,""", """            } else if (is_buffer_transfer) {
                resource_assign(ex, 1);
                effect = vk_exec_effects_declare_buffer_transfer(ex, h->op, a, buffer_transfer,""")
    return one(text, """            } else if (h->op == OP_COPY_B2B) {
                if (!vk_exec_recording_failed()) op_one(ex, h);""", """            } else if (is_buffer_transfer) {
                if (!vk_exec_recording_failed()) op_one(ex, h);""")

def draw(text):
    start = text.index("void *vk_exec_effects_declare_buffer_transfer(")
    end = text.index("static RcRegistryResult update_declare(", start)
    text = text[:start] + """void *vk_exec_effects_declare_buffer_transfer(VkExec *ex, uint32_t opcode, const void *payload,
    VkExecBufferTransfer *transfer, RcRegistryPosition position) {
    EffectDeclaration *d = effect_declaration_new(ex, position);
    d->opcode = opcode;
    d->buffer_transfer = transfer;
    RcRegistryResult result = vk_exec_buffer_transfer_declare(transfer, d->commands, position);
    if (result != RC_REGISTRY_OK) {
        vk_exec_effects_release(d);
        rt_log("vk: ordered buffer transfer declaration registry status %d", (int)result);
        vk_exec_required_graphics_unavailable(ex, opcode, "buffer transfer output declaration unavailable");
        return NULL;
    }
    d->buffer_payload = payload;
    return d;
}

""" + text[end:]
    text = one(text, """    case OP_COPY_B2B:case OP_COPY_B2T:case OP_COPY_T2B:case OP_COPY_T2T:case OP_CLEAR_TEX:
    case OP_CLEAR_BUF:case OP_UPDATE_UB:case OP_REPORT_COUNTER:case OP_SIGNAL_EVENT:xfer=1;break;""", """    case OP_COPY_B2T:case OP_COPY_T2B:case OP_COPY_T2T:case OP_CLEAR_TEX:
    case OP_UPDATE_UB:case OP_REPORT_COUNTER:case OP_SIGNAL_EVENT:xfer=1;break;""")
    return one(text, """        if (opcode == OP_CLEAR_BUF)
            transfer = vk_exec_buffer_transfer_prepare(opcode, payload, &d->buffer_transfer);
        else if (opcode == OP_UPDATE_UB) transfer = update_declare(ex, payload, d->commands);
        if (transfer == RC_REGISTRY_OK && d->buffer_transfer) {
            transfer = vk_exec_buffer_transfer_declare(d->buffer_transfer, d->commands);
            if (transfer == RC_REGISTRY_OK) d->buffer_payload = payload;
            else vk_exec_required_graphics_unavailable(ex, opcode, "buffer transfer output declaration unavailable");
        } else if (transfer != RC_REGISTRY_OK && transfer != RC_REGISTRY_UNSUPPORTED) {
            vk_exec_required_graphics_unavailable(ex, opcode, "buffer output backing capture unavailable");
        }""", """        if (opcode == OP_UPDATE_UB) transfer = update_declare(ex, payload, d->commands);
        if (transfer != RC_REGISTRY_OK && transfer != RC_REGISTRY_UNSUPPORTED)
            vk_exec_required_graphics_unavailable(ex, opcode, "buffer output backing capture unavailable");""")

def exec_header(text):
    return one(text, """RcRegistryResult vk_exec_buffer_transfer_prepare(uint32_t opcode, const void *payload, VkExecBufferTransfer **);
RcRegistryResult vk_exec_buffer_transfer_declare(const VkExecBufferTransfer *, struct ResourceCommandEffects *);
void vk_exec_buffer_transfer_release(VkExecBufferTransfer *);
RcRegistryResult vk_exec_buffer_transfer_sources_prepare(VkExec *, VkExecBufferTransfer *);
// Consumes the selected plan on success or refusal. NULL chooses the existing compatibility path.
void *vk_exec_effects_declare_buffer_transfer(VkExec *, const p_copy_b2b *, VkExecBufferTransfer *, RcRegistryPosition);""", """RcRegistryResult vk_exec_buffer_transfer_prepare(uint32_t opcode, const void *payload, RcRegistryPosition read,
                                                 VkExecBufferTransfer **);
RcRegistryResult vk_exec_buffer_transfer_declare(const VkExecBufferTransfer *, struct ResourceCommandEffects *,
                                                 RcRegistryPosition output);
void vk_exec_buffer_transfer_release(VkExecBufferTransfer *);
RcRegistryResult vk_exec_buffer_transfer_sources_prepare(VkExec *, VkExecBufferTransfer *);
// Consumes the selected plan on success or refusal.
void *vk_exec_effects_declare_buffer_transfer(VkExec *, uint32_t opcode, const void *payload, VkExecBufferTransfer *,
                                              RcRegistryPosition output);""")

def texture(text):
    start = text.index("RcRegistryResult vk_texture_alias_buffer_capture(")
    end = text.index("\nstatic int image_alias_read_capture_locked", start)
    delta = one(text[start:end], """RcRegistryResult vk_texture_alias_buffer_capture(const VkMemSpan *selected, uint64_t address, uint64_t bytes,
    VkTextureAliasRead **out, VkTextureAliasFailure *failure) {
    if (!selected || !out""", """RcRegistryResult vk_texture_alias_buffer_capture(const VkMemSpanCapture *capture, const VkMemSpan *selected,
    uint64_t address, uint64_t bytes, VkTextureAliasRead **out, VkTextureAliasFailure *failure) {
    if (!capture || !selected || !out""")
    delta = one(delta, "    uint32_t count = vk_mem_device_intervals(selected, address, bytes, &mapping);",
        "    uint32_t count = vk_mem_span_capture_device_intervals(capture, selected, address, bytes, &mapping);")
    return text[:start] + delta + text[end:]

def vk_header(text):
    text = one(text, "uint32_t vk_mem_span_input_intervals(const VkMemSpanCapture *, uint64_t address, uint64_t size, RcInterval **);",
        """uint32_t vk_mem_span_input_intervals(const VkMemSpanCapture *, uint64_t address, uint64_t size, RcInterval **);
// Inspect the retained device mapping without claiming a raw-buffer write.
uint32_t vk_mem_span_capture_device_intervals(const VkMemSpanCapture *, const VkMemSpan *, uint64_t address,
                                              uint64_t size, RcInterval **);""")
    return one(text, """RcRegistryResult vk_texture_alias_buffer_capture(const VkMemSpan *, uint64_t address, uint64_t size,
    VkTextureAliasRead **, VkTextureAliasFailure *);""", """RcRegistryResult vk_texture_alias_buffer_capture(const VkMemSpanCapture *, const VkMemSpan *, uint64_t address,
    uint64_t size, VkTextureAliasRead **, VkTextureAliasFailure *);""")

def memory(text):
    first = "uint32_t vk_mem_span_input_intervals(const VkMemSpanCapture *span, uint64_t address, uint64_t size,"
    return one(text, first, """uint32_t vk_mem_span_capture_device_intervals(const VkMemSpanCapture *capture, const VkMemSpan *selected,
                                              uint64_t address, uint64_t size, RcInterval **out) {
    *out = NULL;
    if (!capture || !capture->device_count || !vk_mem_span_capture_current(capture, selected)) return 0;
    return resource_host_interval_slice(capture->device_intervals, capture->device_count, address, size, out);
}

""" + first)

for name, edit in (
    ("runtime/vk_exec_xfer.c", xfer), ("runtime/vk_exec.c", exec_walk),
    ("runtime/vk_exec_draw.c", draw), ("runtime/vk_exec.h", exec_header),
    ("runtime/vk_texture.c", texture), ("runtime/vk.h", vk_header), ("runtime/vk_memory.c", memory),
):
    edit_file(name, edit)
(private / "runtime.patch").write_bytes("".join(patches).encode("utf-8"))
