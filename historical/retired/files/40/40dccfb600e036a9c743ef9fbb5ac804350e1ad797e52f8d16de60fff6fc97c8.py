"""Stage normal first-failure provenance for the retained byte-index widening path."""
from difflib import unified_diff
from hashlib import sha256
import json
from pathlib import Path

out = Path(__file__).resolve().parent
root = Path.cwd()
changes, patch = {}, []

def swap(s, key, value):
    assert s.count(key) == 1, key
    return s.replace(key, value)

def edit(leaf, transform):
    before = (root/leaf).read_bytes()
    assert b"\r\n" not in before
    original = before.decode()
    changed = transform(original)
    assert original != changed
    target = out/"edited"/leaf
    target.parent.mkdir(parents=True,exist_ok=True)
    target.write_bytes(changed.encode())
    changes[leaf] = dict(original=sha256(before).hexdigest(),result=sha256(target.read_bytes()).hexdigest())
    patch.extend(unified_diff(original.splitlines(True),changed.splitlines(True),"a/"+leaf,"b/"+leaf))

def vk_h(s):
    return swap(s,'''    const uint8_t *bytes;
    void *opaque;
} VkExecHostInputRead;''','''    const uint8_t *bytes;
    void *opaque;
    RcInterval mapping; // First exact clipped slice, when the original borrow reached mapping.
    const char *refusal; // The failed check, if recorded.
} VkExecHostInputRead;''')

def exec_h(s):
    return swap(s,'''        VkTextureSampleStatus status;
        uint8_t present;
    } sample;''','''        VkTextureSampleStatus status;
        uint8_t present;
    } sample;
    struct {
        RcRegistryPosition position, actual;
        uint64_t address, bytes, offset;
        VkBuffer buffer;
        const char *initial;
        VkExecHostInputResult initial_result;
        int selected_class;
        uint8_t present, ordered, import_used;
    } index;''')

def memory(s):
    a = "static VkExecHostInputResult host_input_current(const HostInputRead *read) {"
    b = "void vk_exec_host_input_cancel(VkExecHostInputRead *owned) {"
    lo, hi = s.index(a), s.index(b)
    v = s[lo:hi]
    orig = '''static VkExecHostInputResult host_input_current(const HostInputRead *read) {
    if (vk_sync_stopping() || vk_device_is_lost()) return VK_EXEC_HOST_INPUT_STOPPED;
    if (rc_registry_position_compare(read->position, vk_exec_resource_position()) ||
        !vk_mem_span_capture_current(read->span, NULL)) return VK_EXEC_HOST_INPUT_STALE;
    return host_input_result(rc_registry_gpu_capture_read_at(rc_registry_runtime(), read->producer,
                                                             read->ranges, read->count, read->position));
}'''
    new = '''static VkExecHostInputResult host_input_current(const HostInputRead *read, const char **refusal) {
    if (vk_sync_stopping() || vk_device_is_lost()) return VK_EXEC_HOST_INPUT_STOPPED;
    if (rc_registry_position_compare(read->position, vk_exec_resource_position())) {
        *refusal = "host-current-position";
        return VK_EXEC_HOST_INPUT_STALE;
    }
    if (!vk_mem_span_capture_current(read->span, NULL)) {
        *refusal = "host-current-span";
        return VK_EXEC_HOST_INPUT_STALE;
    }
    const VkExecHostInputResult result = host_input_result(rc_registry_gpu_capture_read_at(
        rc_registry_runtime(), read->producer, read->ranges, read->count, read->position));
    *refusal = result == VK_EXEC_HOST_INPUT_READY ? NULL : "host-current-authority";
    return result;
}'''
    v=swap(v,orig,new)
    v=swap(v,'''    if (!out || out->opaque || out->bytes || !span || !selected || !size || size > UINT64_MAX - address ||''',
'''    if (!out || out->opaque || out->bytes) return VK_EXEC_HOST_INPUT_UNSUPPORTED;
    out->mapping = (RcInterval){0};
    out->refusal = "host-begin-range";
    if (!span || !selected || !size || size > UINT64_MAX - address ||''')
    v=swap(v,'''    const PoolRec *pool = span->window;''','''    const PoolRec *pool = span->window;
    out->refusal = "host-begin-provider";''')
    v=swap(v,'''    if (!vk_mem_span_capture_current(span, selected) ||
        rc_registry_position_compare(position, vk_exec_resource_position())) return VK_EXEC_HOST_INPUT_STALE;''',
'''    out->refusal = "host-begin-span";
    if (!vk_mem_span_capture_current(span, selected)) return VK_EXEC_HOST_INPUT_STALE;
    out->refusal = "host-begin-position";
    if (rc_registry_position_compare(position, vk_exec_resource_position())) return VK_EXEC_HOST_INPUT_STALE;''')
    v=swap(v,'''    RcInterval *clipped;
    uint32_t count''','''    out->refusal = "host-begin-mapping";
    RcInterval *clipped;
    uint32_t count''')
    v=swap(v,'''    HostInputRead *read = calloc''','''    out->mapping = clipped[0];
    out->refusal = "host-begin-capacity";
    HostInputRead *read = calloc''')
    v=swap(v,'''    VkExecHostInputResult result = host_input_result(rc_registry_gpu_capture_begin''','''    out->refusal = "host-begin-authority";
    VkExecHostInputResult result = host_input_result(rc_registry_gpu_capture_begin''')
    v=swap(v,'''    if (result == VK_EXEC_HOST_INPUT_READY) result = host_input_current(read);
    if (result == VK_EXEC_HOST_INPUT_READY && !mem_backing_read_hold_at(mapping, address, size))
        result = vk_mem_span_capture_current(span, selected) ? VK_EXEC_HOST_INPUT_BLOCKED : VK_EXEC_HOST_INPUT_STALE;''',
'''    if (result == VK_EXEC_HOST_INPUT_READY) result = host_input_current(read, &out->refusal);
    if (result == VK_EXEC_HOST_INPUT_READY && !mem_backing_read_hold_at(mapping, address, size)) {
        out->refusal = "host-begin-cpu-hold";
        result = vk_mem_span_capture_current(span, selected) ? VK_EXEC_HOST_INPUT_BLOCKED : VK_EXEC_HOST_INPUT_STALE;
    }''')
    v=swap(v,'''    *out = (VkExecHostInputRead){(const uint8_t *)(uintptr_t)address, read};''',
'''    out->bytes = (const uint8_t *)(uintptr_t)address;
    out->opaque = read;
    out->refusal = NULL;''')
    v=swap(v,'''    HostInputRead *read = owned->opaque;
    *owned = (VkExecHostInputRead){0};
    mem_read_release();
    read->mapped = 0;
    VkExecHostInputResult result = host_input_current(read);''',
'''    HostInputRead *read = owned->opaque;
    owned->bytes = NULL;
    owned->opaque = NULL;
    mem_read_release();
    read->mapped = 0;
    VkExecHostInputResult result = host_input_current(read, &owned->refusal);''')
    return s[:lo]+v+s[hi:]

def draw(s):
    lo=s.index("static VkExecHostInputResult graphics_widen_capture(")
    hi=s.index("VkResult vk_exec_draw_graphics_scratch_prepare(",lo)
    v=s[lo:hi]
    v=swap(v,'''                                                   const VkMemSpanCapture *hold) {
    uint64_t address''','''                                                   const VkMemSpanCapture *hold, VkExecHostInputRead *proof) {
    proof->refusal = "selected-input";
    uint64_t address''')
    v=swap(v,'''    RcRegistryPosition read = vk_exec_resource_position();
    if (!rc_registry_position_valid(read)''','''    RcRegistryPosition read = vk_exec_resource_position();
    proof->refusal = "selected-position";
    if (!rc_registry_position_valid(read)''')
    v=swap(v,'''        if (!vk_mem_span_capture_current(hold, span)) return VK_EXEC_HOST_INPUT_STALE;
        graphics_widen_bytes(out, snapshot + descriptor.offset, count, grant->widen_restart);
        if (!vk_usnap_lease_valid_at(&lease, read) || !vk_mem_span_capture_current(hold, span))
            return VK_EXEC_HOST_INPUT_STALE;''','''        proof->refusal = "snapshot-span-before";
        if (!vk_mem_span_capture_current(hold, span)) return VK_EXEC_HOST_INPUT_STALE;
        graphics_widen_bytes(out, snapshot + descriptor.offset, count, grant->widen_restart);
        proof->refusal = "snapshot-lease-after";
        if (!vk_usnap_lease_valid_at(&lease, read)) return VK_EXEC_HOST_INPUT_STALE;
        proof->refusal = "snapshot-span-after";
        if (!vk_mem_span_capture_current(hold, span)) return VK_EXEC_HOST_INPUT_STALE;''')
    v=swap(v,'''        VkExecHostInputRead source = {0};
        VkExecHostInputResult result = vk_exec_host_input_begin(hold, span, address, count, read, &source);
        if (result != VK_EXEC_HOST_INPUT_READY) return result;''','''        VkExecHostInputRead source = {0};
        VkExecHostInputResult result = vk_exec_host_input_begin(hold, span, address, count, read, &source);
        proof->mapping = source.mapping;
        if (result != VK_EXEC_HOST_INPUT_READY) {
            proof->refusal = source.refusal;
            return result;
        }''')
    v=swap(v,'''            vk_exec_host_input_cancel(&source);
            return frozen''','''            proof->refusal = "host-protection-before";
            vk_exec_host_input_cancel(&source);
            return frozen''')
    v=swap(v,'''        result = vk_exec_host_input_finish(&source);
        if (result == VK_EXEC_HOST_INPUT_UNSUPPORTED)''','''        result = vk_exec_host_input_finish(&source);
        proof->refusal = source.refusal;
        if (result == VK_EXEC_HOST_INPUT_UNSUPPORTED)''')
    v=swap(v,'''        if (!mem_protection_range_unchanged(address, count, protection)) return VK_EXEC_HOST_INPUT_STALE;''',
'''        proof->refusal = "host-protection-after";
        if (!mem_protection_range_unchanged(address, count, protection)) return VK_EXEC_HOST_INPUT_STALE;''')
    v=swap(v,'''                                                  VkExecGraphicsScratch *grant) {
    const p_draw_idx *indices = grant->widen_draw;
    uint64_t count = (uint64_t)indices->count;
    if (!graphics_widen_import_current''','''                                                  VkExecGraphicsScratch *grant, VkExecHostInputRead *proof) {
    const p_draw_idx *indices = grant->widen_draw;
    uint64_t count = (uint64_t)indices->count;
    proof->refusal = "import-before";
    if (!graphics_widen_import_current''')
    v=swap(v,'''    if (!vk_mem_cpu_visible_span(span, indices->ibuf, count))''','''    proof->refusal = "import-cpu-visible";
    if (!vk_mem_cpu_visible_span(span, indices->ibuf, count))''')
    v=swap(v,'''        if (!import) return VK_EXEC_HOST_INPUT_STALE;
        hold = import;''','''        proof->refusal = "import-capture";
        if (!import) return VK_EXEC_HOST_INPUT_STALE;
        hold = import;''')
    v=swap(v,'''    vk_mem_span_capture_release(&import);
    if (result != VK_EXEC_HOST_INPUT_READY) return result;
    if (!graphics_widen_import_current''','''    vk_mem_span_capture_release(&import);
    proof->mapping = read.mapping;
    proof->refusal = read.refusal;
    if (result != VK_EXEC_HOST_INPUT_READY) return result;
    proof->refusal = "import-after";
    if (!graphics_widen_import_current''')
    v=swap(v,'''    VkExecHostInputResult source = selected == VK_EXEC_GRAPHICS_COMPAT ? VK_EXEC_HOST_INPUT_UNSUPPORTED :
        native ? graphics_widen_native(ex, draw, grant) : graphics_widen_capture(grant, &draw->index, draw->index_hold);
    if (source == VK_EXEC_HOST_INPUT_UNSUPPORTED && ordered) {
        if (selected == VK_EXEC_GRAPHICS_READY && !vk_mem_lookup(indices->ibuf, (uint64_t)indices->count, &import))
            source = VK_EXEC_HOST_INPUT_STALE;
        else source = graphics_widen_import(draw, &import, grant);
    }''','''    VkExecHostInputRead proof = {.refusal = native ? "native-readback" : "compat-input"};
    VkExecHostInputResult source = selected == VK_EXEC_GRAPHICS_COMPAT ? VK_EXEC_HOST_INPUT_UNSUPPORTED :
        native ? graphics_widen_native(ex, draw, grant) : graphics_widen_capture(grant, &draw->index, draw->index_hold, &proof);
    const char *initial = proof.refusal;
    const VkExecHostInputResult initial_result = source;
    const VkMemSpan *provider = &draw->index;
    if (source == VK_EXEC_HOST_INPUT_UNSUPPORTED && ordered) {
        if (selected == VK_EXEC_GRAPHICS_READY && !vk_mem_lookup(indices->ibuf, (uint64_t)indices->count, &import)) {
            proof.refusal = "import-lookup";
            source = VK_EXEC_HOST_INPUT_STALE;
        } else {
            provider = &import;
            proof = (VkExecHostInputRead){0};
            source = graphics_widen_import(draw, &import, grant, &proof);
        }
    }''')
    v=swap(v,'''    return graphics_scratch_failure(draw, VK_EXEC_PREPARATION_MAPPING,
        source == VK_EXEC_HOST_INPUT_STALE ? VK_EXEC_GRAPHICS_INVALIDATED : VK_EXEC_GRAPHICS_UNAVAILABLE,
        source, VK_MUSE_IB);''','''    const VkExecGraphicsResult result = source == VK_EXEC_HOST_INPUT_STALE ?
        VK_EXEC_GRAPHICS_INVALIDATED : VK_EXEC_GRAPHICS_UNAVAILABLE;
    vk_exec_graphics_failure_set(draw, &(VkExecPreparationFailure){.owner = VK_EXEC_PREPARATION_SCRATCH,
        .reason = VK_EXEC_PREPARATION_MAPPING, .result = result, .detail = source,
        .role = VK_MUSE_IB, .slot = UINT32_MAX, .range = proof.mapping, .stage = proof.refusal,
        .index = {.present = 1, .position = draw->read_position, .address = indices->ibuf,
            .actual = vk_exec_resource_position(), .bytes = (uint64_t)indices->count, .buffer = provider->buffer, .offset = provider->offset,
            .selected_class = provider->cls, .initial = initial, .initial_result = initial_result,
            .ordered = ordered != 0, .import_used = provider == &import}});
    return result;''')
    return s[:lo]+v+s[hi:]

def execution(s):
    return swap(s,'''        if (failure->sample.present) {''',r'''        if (failure->index.present) {
            rt_log("vk: required graphics index widening read=%llu/%llu actual=%llu/%llu stage=%s initial=%d/%s ordered=%u "
                "import=%u address=0x%llx bytes=0x%llx buffer=%p offset=0x%llx class=%d",
                (unsigned long long)failure->index.position.scene, (unsigned long long)failure->index.position.ordinal,
                (unsigned long long)failure->index.actual.scene, (unsigned long long)failure->index.actual.ordinal,
                failure->stage ? failure->stage : "unrecorded", failure->index.initial_result,
                failure->index.initial ? failure->index.initial : "unrecorded", failure->index.ordered,
                failure->index.import_used, (unsigned long long)failure->index.address,
                (unsigned long long)failure->index.bytes, (void *)failure->index.buffer,
                (unsigned long long)failure->index.offset, failure->index.selected_class);
        }
        if (failure->sample.present) {''')

for name, change in (("runtime/vk.h",vk_h),("runtime/vk_exec.h",exec_h),("runtime/vk_memory.c",memory),
                     ("runtime/vk_exec_draw.c",draw),("runtime/vk_exec.c",execution)):
    edit(name,change)
file=out/"widen-origin.patch"
file.write_bytes("".join(patch).encode())
(out/"manifest.json").write_text(json.dumps({"files":changes,"patch":file.name,"patch_sha256":sha256(file.read_bytes()).hexdigest()},indent=2)+"\n")
print(sha256(file.read_bytes()).hexdigest())

