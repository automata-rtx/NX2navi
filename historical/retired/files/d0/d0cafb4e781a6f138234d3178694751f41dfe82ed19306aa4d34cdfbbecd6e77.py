import difflib, hashlib, json, pathlib, shutil
root=pathlib.Path(__file__).resolve().parents[2]
work=root/"build"
base=work/"next-joint-foundation-native"
frozen=pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/base.name/"worktree-frozen"
dest=work/"diagnostic-next7-ordered-ubo-origin"
dest.mkdir(exist_ok=True)
sha=lambda value:hashlib.sha256(value).hexdigest()
review=json.loads((base/"live-capture.json").read_text())
check=json.loads((base/"checkpoint-verification.json").read_text())
changes={
"runtime/vk_exec_draw.c": [
("""static int uniform_native_update_descriptor(VkExec *ex, uint64_t addr, uint64_t size, uint64_t alignment,""",
"""static int trace_startup_uniform(RcRegistryPosition read) {
    return read.scene <= 10 && read.ordinal <= 1400 && rt_knob("PROBE_ORDERED_UNIFORM_ORIGIN", "0") == 1;
}

static int uniform_native_update_descriptor(VkExec *ex, uint64_t addr, uint64_t size, uint64_t alignment,"""),
("""    if (read.scene != ex->fence) return 0;
    VkMemSpan span;
    VkMemSpanCapture *capture = NULL;
    if (vk_mem_span_native_input(addr, size, 0, &span, &capture) != RC_REGISTRY_OK) return 0;
    int valid = span.buffer && span.avail >= size && span.offset % alignment == 0 &&
        vk_exec_uniform_update_native(ex, addr, size, &span, capture) == VK_EXEC_UNIFORM_UPDATE_READY &&
        vk_mem_span_record_input(capture, &span);""",
"""    if (read.scene != ex->fence) return 0;
    VkMemSpan span = {0};
    VkMemSpanCapture *capture = NULL;
    const int trace = trace_startup_uniform(read);
    RcRegistryResult native = vk_mem_span_native_input(addr, size, 0, &span, &capture);
    if (native != RC_REGISTRY_OK) {
        if (trace) rt_log("vk: ordered uniform candidate scene %llu/%llu guest %#llx+%#llx native result %d",
            (unsigned long long)read.scene, (unsigned long long)read.ordinal, (unsigned long long)addr,
            (unsigned long long)size, native);
        return 0;
    }
    int aligned = span.buffer && span.avail >= size && span.offset % alignment == 0;
    VkExecUniformUpdateRead update = aligned ? vk_exec_uniform_update_native(ex, addr, size, &span, capture)
                                             : VK_EXEC_UNIFORM_UPDATE_NONE;
    int valid = aligned && update == VK_EXEC_UNIFORM_UPDATE_READY && vk_mem_span_record_input(capture, &span);
    if (trace) rt_log("vk: ordered uniform candidate scene %llu/%llu guest %#llx+%#llx alignment %llu native %p+%#llx available %#llx class %d hold %p update %d recorded %d",
        (unsigned long long)read.scene, (unsigned long long)read.ordinal, (unsigned long long)addr, (unsigned long long)size,
        (unsigned long long)alignment, (void *)span.buffer, (unsigned long long)span.offset,
        (unsigned long long)span.avail, span.cls, (void *)capture, update, valid);"""),
("""        if (!uniform_buffer_descriptor(ex, b->addr, size, align, required, VK_MUSE_UBO, &bi, &bytes))
            return (VkDescriptorBufferInfo){0};""",
"""        if (!uniform_buffer_descriptor(ex, b->addr, size, align, required, VK_MUSE_UBO, &bi, &bytes)) {
            RcRegistryPosition read = vk_exec_resource_position();
            if (required && trace_startup_uniform(read))
                rt_log("vk: ordered uniform required slot scene %llu/%llu program %llu stage %d shader cbuf %d guest slot %d addr %#llx bound size %#llx chosen size %#llx",
                    (unsigned long long)read.scene, (unsigned long long)read.ordinal,
                    (unsigned long long)(ex->prog ? ex->prog->serial : 0), st, slot, slot - 3,
                    (unsigned long long)b->addr, (unsigned long long)b->size, (unsigned long long)size);
            return (VkDescriptorBufferInfo){0};
        }"""),
("""    if (UPD.fence != ex->fence || !UPD.n || !bytes || bytes > UINT64_MAX - address) return VK_EXEC_UNIFORM_UPDATE_NONE;
    uint32_t top = vk_exec_upd_top(UPD.n);""",
"""    RcRegistryPosition read_pos = vk_exec_resource_position();
    int trace = trace_startup_uniform(read_pos);
    if (trace) rt_log("vk: ordered uniform UpdateUniform journal scene %llu/%llu journal scene %llu entries %u watched %d",
        (unsigned long long)read_pos.scene, (unsigned long long)read_pos.ordinal,
        (unsigned long long)UPD.fence, UPD.n, UPD.watched);
    if (UPD.fence != ex->fence || !UPD.n || !bytes || bytes > UINT64_MAX - address) return VK_EXEC_UNIFORM_UPDATE_NONE;
    uint32_t top = vk_exec_upd_top(UPD.n);"""),
("""        if (result == VK_EXEC_UNIFORM_UPDATE_NONE) continue;
        if (result == VK_EXEC_UNIFORM_UPDATE_READY) {""",
"""        if (result == VK_EXEC_UNIFORM_UPDATE_NONE) continue;
        if (trace) rt_log("vk: ordered uniform UpdateUniform match %d source write %llu/%llu original guest %#llx..%#llx actual buffer %p offset %#llx segments %u",
            result, (unsigned long long)entry->written.scene, (unsigned long long)entry->written.ordinal,
            (unsigned long long)entry->lo, (unsigned long long)entry->hi, (void *)entry->span.buffer,
            (unsigned long long)offset, entry->count);
        if (result == VK_EXEC_UNIFORM_UPDATE_READY) {"""),
("""    d->opcode=opcode;
    d->native_bindings=1;
    d->buffer_scratch=buffer_scratch_adopt""",
"""    d->opcode=opcode;
    if (trace_startup_uniform(position))
        rt_log("vk: ordered uniform declaration %llu/%llu op %u %s exact-dispatch",
            (unsigned long long)position.scene, (unsigned long long)position.ordinal, opcode, nvn_op_name(opcode));
    d->native_bindings=1;
    d->buffer_scratch=buffer_scratch_adopt"""),
("""    d->opcode=opcode;
    d->native_bindings=graphics && graphics_current""",
"""    d->opcode=opcode;
    if (trace_startup_uniform(position))
        rt_log("vk: ordered uniform declaration %llu/%llu op %u %s",
            (unsigned long long)position.scene, (unsigned long long)position.ordinal, opcode, nvn_op_name(opcode));
    d->native_bindings=graphics && graphics_current"""),
("""    if(d->gpa_unknown)effect_stats.unknown_gpa_commands++;
    if(d->gpa_unknown || d->gpa_count || d->gpa_declared)""",
"""    if(d->gpa_unknown)effect_stats.unknown_gpa_commands++;
    if (trace_startup_uniform(d->position))
        rt_log("vk: ordered uniform declaration effects %llu/%llu op %u gpa_unknown %d gpa_count %u native transfer %d storage phase %d",
           (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal, d->opcode,
           d->gpa_unknown, d->gpa_count, d->buffer_transfer != NULL, d->storage_phase != NULL);
    if(d->gpa_unknown || d->gpa_count || d->gpa_declared)""")],
"runtime/vk_usnap.c":[
("""    if (evidence == RC_GPU_CAPTURE_EARLIER_BUFFER) return VK_USNAP_RESOLVE_ORDERED_PRODUCER;""",
"""    if (evidence == RC_GPU_CAPTURE_EARLIER_BUFFER) {
        if (read.scene <= 10 && read.ordinal <= 1400 && rt_knob("PROBE_ORDERED_UNIFORM_ORIGIN", "0") == 1)
            rt_log("vk: ordered uniform capture %llu/%llu guest %#llx+%#llx original snapshot %p+%#llx region %#llx..%#llx capture %llu disposition %d",
                (unsigned long long)read.scene, (unsigned long long)read.ordinal, (unsigned long long)addr,
                (unsigned long long)n, U.arena ? (void *)U.arena->buf : NULL, (unsigned long long)off,
                (unsigned long long)r->lo, (unsigned long long)r->hi, (unsigned long long)U.capture, result);
        return VK_USNAP_RESOLVE_ORDERED_PRODUCER;
    }""")],
"runtime/resource_core_registry.c":[
("""#include "platform/platform.h"
#endif""",
"""#include "platform/platform.h"
#include "host.h"
#endif"""),
("""    int blocked, ordered, classify;
} GpuCaptureBlocker;""",
"""    int blocked, ordered, classify, trace;
    RcSourceRange request;
    uint32_t traced;
} GpuCaptureBlocker;"""),
("""    if (writer->state == WRITE_PENDING && positioned && !earlier) return 0;
    blocker->blocked = 1;""",
"""    if (writer->state == WRITE_PENDING && positioned && !earlier) return 0;
#ifndef RC_REGISTRY_SINGLE_THREADED
    if (blocker->trace && blocker->traced++ < 32) {
        RcSourceRange requested = blocker->request, written = writer->interval.range;
        uint64_t lo = requested.offset > written.offset ? requested.offset : written.offset;
        uint64_t read_end = requested.offset + requested.size, write_end = written.offset + written.size;
        uint64_t hi = read_end < write_end ? read_end : write_end;
        rt_log("vk: ordered uniform writer read %llu/%llu requested %llu:%#llx+%#llx writer %llu/%llu id %llu span %llu:%#llx+%#llx overlap %#llx+%#llx state %d kind %d earlier %d unordered %d guard %d full %d origin %p",
           (unsigned long long)blocker->read.scene, (unsigned long long)blocker->read.ordinal,
           (unsigned long long)requested.backing, (unsigned long long)requested.offset, (unsigned long long)requested.size,
           (unsigned long long)writer->position.scene, (unsigned long long)writer->position.ordinal,
           (unsigned long long)writer->id, (unsigned long long)written.backing, (unsigned long long)written.offset,
           (unsigned long long)written.size, (unsigned long long)lo, (unsigned long long)(hi > lo ? hi - lo : 0),
           writer->state, writer->kind, earlier, writer->unordered, writer->guard,
           lo == requested.offset && hi == read_end, (void *)writer->diagnostic_origin);
    }
#endif
    blocker->blocked = 1;"""),
("""    GpuCaptureBlocker blocker = {.read = read, .ordered = 1, .classify = evidence != NULL};
    for (uint32_t i = 0; i < count && result == RC_REGISTRY_OK; i++) {
        if (!gpu_capture_covers(capture, ranges[i])) result = RC_REGISTRY_INVALID;
        else if (authority_overlaps(r, ranges[i], gpu_capture_live_blocker, &blocker)) result = RC_REGISTRY_BLOCKED;
    }""",
"""    GpuCaptureBlocker blocker = {.read = read, .ordered = 1, .classify = evidence != NULL};
#ifndef RC_REGISTRY_SINGLE_THREADED
    blocker.trace = blocker.classify && read.scene <= 10 && read.ordinal <= 1400 &&
        rt_knob("PROBE_ORDERED_UNIFORM_ORIGIN", "0") == 1;
#endif
    for (uint32_t i = 0; i < count && result == RC_REGISTRY_OK; i++) {
        if (!gpu_capture_covers(capture, ranges[i])) result = RC_REGISTRY_INVALID;
        else {
            blocker.request = ranges[i];
            if (authority_overlaps(r, ranges[i], gpu_capture_live_blocker, &blocker)) result = RC_REGISTRY_BLOCKED;
        }
    }""")]
}
info,diffs={},[]
for name,pairs in changes.items():
    orig=(frozen/name).read_bytes()
    assert sha(orig)==review["worktree_paths"][name]
    out=orig.decode().replace("\r\n","\n")
    for old,new in pairs:
        assert out.count(old)==1,(name,old[:70],out.count(old))
        out=out.replace(old,new)
    if b"\r\n" in orig:out=out.replace("\n","\r\n")
    payload=dest/"archive-overlay"/name
    payload.parent.mkdir(parents=True,exist_ok=True)
    raw=out.encode()
    payload.write_bytes(raw)
    info[name]={"original":sha(orig),"result":sha(raw),"payload":str(payload)}
    diffs.extend(difflib.unified_diff(orig.decode().splitlines(keepends=True),out.splitlines(keepends=True),"a/"+name,"b/"+name))
patch="".join(diffs).encode()
(dest/"reviewed.patch").write_bytes(patch)
spec={"label":"Attribute startup ordered uniform producer through actual native address and all normalized prior writer spans",
      "chain":[{"directory":base.name,"exe_sha256":check["exe_sha256"],"archive_sha256":check["archive_sha256"]}],
      "files":info,"recompile":sorted(info),"patch":"reviewed.patch","patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(spec,indent=2)+"\n")
for n in ("fg_companion.py","resource-path-game-stage.json"): shutil.copy2(base/n,dest/n)
run=(base/"run_correctness.py").read_text()
str_settings='    if no_pipe_prebuild:\n        settings["PIPE_PREBUILD"] = "0"\n'
assert run.count(str_settings)==1
run=run.replace(str_settings,'    settings["PROBE_ORDERED_UNIFORM_ORIGIN"] = "1"\n'+str_settings)
(dest/"run_correctness.py").write_text(run)
print(dest,sha(patch))

