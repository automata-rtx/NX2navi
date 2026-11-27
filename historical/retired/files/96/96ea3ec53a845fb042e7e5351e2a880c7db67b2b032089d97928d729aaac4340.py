from pathlib import Path
import difflib,hashlib,json
stage=Path("build/private-pool-index-input/trace-on-60855")
stage.mkdir(parents=True,exist_ok=True)
base=Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/diagnostic-next7-finite-pool/archived-input/runtime")
path="vk_exec_draw.c"
raw=(base/path).read_bytes()
a=raw.decode().replace("\r\n","\n")
s=a
def once(x,y):
 global s
 assert s.count(x)==1,(s.count(x),x)
 s=s.replace(x,y,1)
once("static void pool_index_snapshot_release(void *arg) {","""static void pool_index_trace(RcRegistryPosition read, const char *phase, int result,
                             const PoolIndexInput *input, uint64_t value) {
    const char *enabled = cfg_get("NX2NAVI_POOL_INDEX_INPUT_TRACE");
    if (!enabled || strcmp(enabled, "1")) return;
    if (read.ordinal != 1376 && read.ordinal != 2082 && read.ordinal != 11546 &&
        __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) < 1900) return;
    static volatile int32_t logged;
    if (plat_inc32(&logged) > 400) return;
    rt_log("vk: pool index provider %llu/%llu %s result %d stage %d binding %u kind %d "
           "guest %#llx+%#llx native %p offset %#llx cls %d descriptor %p range %#llx detail %#llx",
           (unsigned long long)read.scene, (unsigned long long)read.ordinal, phase, result,
           input ? input->stage : -1, input && input->resource ? input->resource->binding : UINT32_MAX,
           input ? (int)input->kind : -1, input ? (unsigned long long)input->bound.addr : 0,
           input ? (unsigned long long)input->bound.size : 0, input ? (void *)input->span.buffer : NULL,
           input ? (unsigned long long)input->span.offset : 0, input ? input->span.cls : 0,
           input ? (void *)input->descriptor.buffer : NULL,
           input ? (unsigned long long)input->descriptor.range : 0,
           (unsigned long long)value);
}

static void pool_index_snapshot_release(void *arg) {""")
once("""    if (finite) {
        inputs->finite = 1;""","""    pool_index_trace(draw->read_position, finite ? "grant" : "abandon", finite, NULL, inputs->count);
    if (finite) {
        inputs->finite = 1;""")
once("""    if (!vk_usnap_find_lease_at(input->bound.addr, size, LIM.ubo_align, read, &input->descriptor, &input->lease)) return 0;""",
     """    if (!vk_usnap_find_lease_at(input->bound.addr, size, LIM.ubo_align, read, &input->descriptor, &input->lease)) {
        pool_index_trace(read, "uniform-lease", 0, input, size);
        return 0;
    }""")
once("""    if (vk_mem_span_prepare_native_input(address, size, 1, vk_exec_mirror_input_policy(ex, 1),
                                        &input->span, &input->native) != RC_REGISTRY_OK ||
        input->span.offset % LIM.sbo_align) return 0;""","""    RcRegistryResult selected = vk_mem_span_prepare_native_input(address, size, 1, vk_exec_mirror_input_policy(ex, 1),
                                                                  &input->span, &input->native);
    pool_index_trace(read, "selected-native", selected, input, size);
    if (selected != RC_REGISTRY_OK || input->span.offset % LIM.sbo_align) return 0;""")
once("""    if (!vk_mem_span_input_cpu_visible(input->native)) return 1;""",
     """    int cpu_visible = vk_mem_span_input_cpu_visible(input->native);
    pool_index_trace(read, "native-cpu-visible", cpu_visible, input, input->range_count);
    if (!cpu_visible) return 1;""")
once("""    VkSyncProgressResult progress = vk_exec_copy_native_input(ex, &input->span, input->native, input->ranges,
                                                               input->range_count, draw->read_position, &copy);""",
     """    VkSyncProgressResult progress = vk_exec_copy_native_input(ex, &input->span, input->native, input->ranges,
                                                               input->range_count, draw->read_position, &copy);
    pool_index_trace(draw->read_position, "native-copy", progress, input, input->word_count);
    if (progress == VK_SYNC_PROGRESS_UNAVAILABLE && input->range_count) {
        RcRegistryReadBlocker blocker;
        if (rc_registry_diagnose_read_blocker(rc_registry_runtime(), input->ranges[0].range, draw->read_position, &blocker))
            pool_index_trace(draw->read_position, "overlap-kind", blocker.reason, input, blocker.guard_reason);
    }""")
once("""    input->offsets[input->word_count++] = byte_offset;
    return 2;""",
     """    input->offsets[input->word_count++] = byte_offset;
    pool_index_trace(draw->read_position, "ordered-word", 2, input, byte_offset);
    return 2;""")
# Distinguish the graphics/evaluator entry from helper-side provider refusals; no selector decisions are altered.
once("""    if (!PL.partially_bound) return 0;
    RcRegistryPosition read=vk_exec_resource_position();""",
     """    RcRegistryPosition read=vk_exec_resource_position();
    pool_index_trace(read, "evaluator-enter", PL.partially_bound, NULL, draw->program_serial);
    if (!PL.partially_bound) return 0;""")
once("""    if (available!=1) {
        draw->pool_indices.count=0;""",
     """    pool_index_trace(read, "evaluator-exit", available, NULL, draw->pool_indices.count);
    if (available!=1) {
        draw->pool_indices.count=0;""")
(stage/path).write_text(s,newline="\n")
diff=''.join(difflib.unified_diff(a.splitlines(keepends=True),s.splitlines(keepends=True),"a/runtime/"+path,"b/runtime/"+path)).encode()
(stage/'reviewed.patch').write_bytes(diff)
(stage/'hashes.json').write_text(json.dumps({'patch':hashlib.sha256(diff).hexdigest(),'input':hashlib.sha256(raw).hexdigest(),
   'output':hashlib.sha256((stage/path).read_bytes()).hexdigest()},indent=2)+'\n')
