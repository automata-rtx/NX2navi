from difflib import unified_diff
from hashlib import sha256
import json
from pathlib import Path

repo = Path.cwd()
checkpoint = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-retained-argument-mirror")
frozen = checkpoint / "worktree-frozen"
out = repo / "build/private-widen-index-refusal"
changed, patch = {}, []

def replace(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)

def update(text, start, end, edit):
    lo = text.index(start)
    hi = text.index(end, lo + len(start))
    return text[:lo] + edit(text[lo:hi]) + text[hi:]

def write(name, edit):
    p = frozen / name
    src = p.read_bytes()
    before = src.decode("utf-8")
    assert "\r\n" not in before
    after = edit(before)
    assert after != before
    dst = out / "overlay" / name
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(after.encode())
    changed[name] = dict(base_sha256=sha256(src).hexdigest(), overlay_sha256=sha256(dst.read_bytes()).hexdigest(), file=str(dst))
    patch.extend(unified_diff(before.splitlines(True), after.splitlines(True), fromfile="a/"+name, tofile="b/"+name))

def widen_capture(s):
    s = replace(s, "const VkMemSpanCapture *hold) {", "const VkMemSpanCapture *hold, const char **branch) {")
    s = replace(s, """    if (!span || span->alloc || !hold || !address""", """    *branch = "capture-input";
    if (!span || span->alloc || !hold || !address""")
    s = replace(s, """    if (!rc_registry_position_valid(read)""", """    *branch = "capture-position";
    if (!rc_registry_position_valid(read)""")
    s = replace(s, """        if (!vk_mem_span_capture_current(hold, span))""", """        *branch = "snapshot-before";
        if (!vk_mem_span_capture_current(hold, span))""")
    s = replace(s, """        if (!vk_usnap_lease_valid_at(&lease, read)""", """        *branch = "snapshot-after";
        if (!vk_usnap_lease_valid_at(&lease, read)""")
    s = replace(s, """        VkExecHostInputResult result = vk_exec_host_input_begin(hold, span, address, count, read, &source);
        if (result != VK_EXEC_HOST_INPUT_READY) return result;""", """        VkExecHostInputResult result = vk_exec_host_input_begin(hold, span, address, count, read, &source);
        if (result != VK_EXEC_HOST_INPUT_READY) {
            *branch = vk_mem_widen_host_input_branch();
            return result;
        }""")
    s = replace(s, """        if (!stable || !mem_protection_range_unchanged""", """        *branch = "protection-before";
        if (!stable || !mem_protection_range_unchanged""")
    s = replace(s, """        result = vk_exec_host_input_finish(&source);""", """        result = vk_exec_host_input_finish(&source);
        *branch = vk_mem_widen_host_input_branch();""")
    s = replace(s, """        if (!mem_protection_range_unchanged(address, count, protection))""", """        *branch = "protection-after";
        if (!mem_protection_range_unchanged(address, count, protection))""")
    return s

def widen_import(s):
    s = replace(s, "VkExecGraphicsScratch *grant) {", "VkExecGraphicsScratch *grant, const char **branch) {")
    s = replace(s, """    if (!vk_mem_cpu_visible_span""", """    *branch = "import-cpu-visible";
    if (!vk_mem_cpu_visible_span""")
    s = replace(s, """        if (!import) return VK_EXEC_HOST_INPUT_STALE;""", """        *branch = "import-capture";
        if (!import) return VK_EXEC_HOST_INPUT_STALE;""")
    s = replace(s, """    vk_mem_span_capture_release(&import);
    if (result != VK_EXEC_HOST_INPUT_READY) return result;
    if (!graphics_widen_import_current""", """    *branch = vk_mem_widen_host_input_branch();
    vk_mem_span_capture_release(&import);
    if (result != VK_EXEC_HOST_INPUT_READY) return result;
    *branch = "import-after";
    if (!graphics_widen_import_current""")
    s = replace(s, """    uint64_t count = (uint64_t)indices->count;
    if (!graphics_widen_import_current""", """    uint64_t count = (uint64_t)indices->count;
    *branch = "import-before";
    if (!graphics_widen_import_current""")
    return s

def widen_prepare(s):
    s = replace(s, """    VkExecHostInputResult source = selected == VK_EXEC_GRAPHICS_COMPAT ? VK_EXEC_HOST_INPUT_UNSUPPORTED :
        native ? graphics_widen_native(ex, draw, grant) : graphics_widen_capture(grant, &draw->index, draw->index_hold);
    if (source == VK_EXEC_HOST_INPUT_UNSUPPORTED && ordered) {
        if (selected == VK_EXEC_GRAPHICS_READY && !vk_mem_lookup(indices->ibuf, (uint64_t)indices->count, &import))
            source = VK_EXEC_HOST_INPUT_STALE;
        else source = graphics_widen_import(draw, &import, grant);
    }""",
"""    const char *branch = native ? "native-readback" : "compat-input";
    VkExecHostInputResult source = selected == VK_EXEC_GRAPHICS_COMPAT ? VK_EXEC_HOST_INPUT_UNSUPPORTED :
        native ? graphics_widen_native(ex, draw, grant) : graphics_widen_capture(grant, &draw->index, draw->index_hold, &branch);
    const char *initial_branch = branch;
    const VkExecHostInputResult initial = source;
    int used_import = 0;
    if (source == VK_EXEC_HOST_INPUT_UNSUPPORTED && ordered) {
        if (selected == VK_EXEC_GRAPHICS_READY && !vk_mem_lookup(indices->ibuf, (uint64_t)indices->count, &import)) {
            source = VK_EXEC_HOST_INPUT_STALE;
            branch = "import-lookup";
        } else {
            used_import = 1;
            source = graphics_widen_import(draw, &import, grant, &branch);
        }
    }""")
    s = replace(s, """    return graphics_scratch_failure(draw, VK_EXEC_PREPARATION_MAPPING,""",
"""    if (cfg_bool("NX2NAVI_WIDEN_INDEX_TRACE")) {
        static unsigned reported;
        if (__atomic_fetch_add(&reported, 1, __ATOMIC_RELAXED) < 4) {
            const RcRegistryPosition read = vk_exec_resource_position();
            rt_log("vk: index-widen refusal read=%llu/%llu original=%llu/%llu program=%llu "
                   "address=%#llx count=%d mode=%d restart=%d selected=%d native=%d ordered=%d "
                   "initial=%d/%s result=%d/%s import=%d scratch-bytes=%llu pass=%d",
                (unsigned long long)read.scene, (unsigned long long)read.ordinal,
                (unsigned long long)draw->read_position.scene, (unsigned long long)draw->read_position.ordinal,
                (unsigned long long)draw->program_serial, (unsigned long long)indices->ibuf,
                indices->count, indices->itype, draw->restart, selected, native, ordered,
                initial, initial_branch, source, branch, used_import, (unsigned long long)bytes, ex->in_pass);
            vk_mem_widen_argument_observe(draw->index_hold, &draw->index, used_import ? &import : NULL);
        }
    }
    return graphics_scratch_failure(draw, VK_EXEC_PREPARATION_MAPPING,""")
    return s

def draw(s):
    s = replace(s, """static VkExecHostInputResult graphics_widen_capture(""",
"""const char *vk_mem_widen_host_input_branch(void);
void vk_mem_widen_argument_observe(const VkMemSpanCapture *, const VkMemSpan *, const VkMemSpan *);

static VkExecHostInputResult graphics_widen_capture(""")
    s = update(s, "static VkExecHostInputResult graphics_widen_capture(", "static int graphics_widen_import_current(", widen_capture)
    s = update(s, "static VkExecHostInputResult graphics_widen_import(", "static VkExecHostInputResult graphics_widen_native(", widen_import)
    return update(s, "static VkExecGraphicsResult graphics_widen_prepare(VkExec *ex, VkExecGraphicsDraw *draw,\n",
                  "VkResult vk_exec_draw_graphics_scratch_prepare(", widen_prepare)

def host_current(s):
    s = replace(s, """    if (vk_sync_stopping() || vk_device_is_lost())""", """    widen_host_input_branch = "host-current-stopped";
    if (vk_sync_stopping() || vk_device_is_lost())""")
    s = replace(s, """    if (rc_registry_position_compare(read->position, vk_exec_resource_position()) ||
        !vk_mem_span_capture_current(read->span, NULL)) return VK_EXEC_HOST_INPUT_STALE;
    return host_input_result""",
"""    widen_host_input_branch = "host-current-position";
    if (rc_registry_position_compare(read->position, vk_exec_resource_position())) return VK_EXEC_HOST_INPUT_STALE;
    widen_host_input_branch = "host-current-span";
    if (!vk_mem_span_capture_current(read->span, NULL)) return VK_EXEC_HOST_INPUT_STALE;
    widen_host_input_branch = "host-current-registry";
    return host_input_result""")
    return s

def host_begin(s):
    s = replace(s, """    if (!out ||""", """    widen_host_input_branch = "host-begin-range";
    if (!out ||""")
    s = replace(s, """    const PoolRec *pool = span->window;""", """    const PoolRec *pool = span->window;
    widen_host_input_branch = "host-begin-provider";""")
    s = replace(s, """    if (!vk_mem_span_capture_current(span, selected) ||
        rc_registry_position_compare(position, vk_exec_resource_position())) return VK_EXEC_HOST_INPUT_STALE;""",
"""    widen_host_input_branch = "host-begin-span";
    if (!vk_mem_span_capture_current(span, selected)) return VK_EXEC_HOST_INPUT_STALE;
    widen_host_input_branch = "host-begin-position";
    if (rc_registry_position_compare(position, vk_exec_resource_position())) return VK_EXEC_HOST_INPUT_STALE;""")
    s = replace(s, """    VkExecHostInputResult result = host_input_result""",
"""    widen_host_input_branch = "host-begin-registry";
    VkExecHostInputResult result = host_input_result""")
    s = replace(s, """    if (result == VK_EXEC_HOST_INPUT_READY && !mem_backing_read_hold_at(mapping, address, size))
        result = vk_mem_span_capture_current(span, selected) ? VK_EXEC_HOST_INPUT_BLOCKED : VK_EXEC_HOST_INPUT_STALE;""",
"""    if (result == VK_EXEC_HOST_INPUT_READY && !mem_backing_read_hold_at(mapping, address, size)) {
        widen_host_input_branch = "host-begin-cpu-read-hold";
        result = vk_mem_span_capture_current(span, selected) ? VK_EXEC_HOST_INPUT_BLOCKED : VK_EXEC_HOST_INPUT_STALE;
    }""")
    return s

def memory(s):
    s = replace(s, """static VkExecHostInputResult host_input_current(""",
"""static _Thread_local const char *widen_host_input_branch;

const char *vk_mem_widen_host_input_branch(void) {
    return widen_host_input_branch ? widen_host_input_branch : "host-unknown";
}

void vk_mem_widen_argument_observe(const VkMemSpanCapture *capture, const VkMemSpan *selected,
                                   const VkMemSpan *imported) {
    if (!capture) {
        rt_log("vk: index-widen provider absent held capture; import buffer %p offset %#llx class %d",
            imported ? (void *)imported->buffer : NULL, (unsigned long long)(imported ? imported->offset : 0),
            imported ? imported->cls : -1);
        return;
    }
    plat_mutex_lock_shared(&pool_lock);
    const PoolRec *window = capture->window;
    const pidx_ent *found = pidx_find(&pool_index, capture->address, capture->size);
    RcInterval first = {0};
    uint32_t count = 0;
    if (capture->device_count) first = capture->device_intervals[0];
    else {
        const RcInterval *ranges = mem_backing_intervals(capture->host ? capture->host : window->host_backing, &count);
        for (uint32_t i = 0; i < count; ++i) if (ranges[i].address <= capture->address &&
            capture->address - ranges[i].address < ranges[i].range.size) {
            first = ranges[i];
            first.range.offset += capture->address - first.address;
            break;
        }
    }
    rt_log("vk: index-widen provider address=%#llx+%#llx capture-buffer=%p/%#llx selected-buffer=%p/%#llx "
           "import-buffer=%p/%#llx class=%d/%d native=%d span-current=%d same-window=%d "
           "pool-kind=%d pool-state=%d capture-inc=%llu pool-inc=%llu import-scene=%llu/%llu map=%llu/%llu/%#llx",
        (unsigned long long)capture->address, (unsigned long long)capture->size,
        (void *)capture->selected.buffer, (unsigned long long)capture->selected.offset,
        (void *)selected->buffer, (unsigned long long)selected->offset,
        imported ? (void *)imported->buffer : NULL, (unsigned long long)(imported ? imported->offset : 0),
        selected->cls, imported ? (int)imported->cls : -1, capture->native_input,
        span_capture_match(capture, selected), !!found && found->buf == window, window->kind, window->mstate,
        (unsigned long long)capture->mirror_incarnation, (unsigned long long)window->mirror_incarnation,
        (unsigned long long)capture->import_mirror_scene, (unsigned long long)mirror_import_scene(window),
        (unsigned long long)first.mapping, (unsigned long long)first.range.backing,
        (unsigned long long)first.range.offset);
    plat_mutex_unlock_shared(&pool_lock);
}

static VkExecHostInputResult host_input_current(""")
    s = update(s, "static VkExecHostInputResult host_input_current(", "static void host_input_dispose(", host_current)
    return update(s, "static VkExecHostInputResult host_input_begin(", "VkExecHostInputResult vk_exec_host_input_begin(", host_begin)

write("runtime/vk_exec_draw.c", draw)
write("runtime/vk_memory.c", memory)
p = out / "widen-refusal.patch"
p.write_bytes("".join(patch).encode())
(out / "manifest.json").write_text(json.dumps(dict(patch_sha256=sha256(p.read_bytes()).hexdigest(), files=changed), indent=2)+"\n")
print(sha256(p.read_bytes()).hexdigest())
