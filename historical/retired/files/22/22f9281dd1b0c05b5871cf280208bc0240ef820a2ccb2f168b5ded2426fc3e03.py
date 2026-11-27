import difflib,hashlib,json,pathlib,shutil
root=pathlib.Path.cwd().resolve()
base=root/"build/next-joint-bound-uniform-native"
frozen=pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/base.name/"worktree-frozen"
dest=root/"build/diagnostic-next7-ubo-unavailable"
dest.mkdir(exist_ok=True)
cap=json.loads((base/"live-capture.json").read_text())
checked=json.loads((base/"checkpoint-verification.json").read_text())
sha=lambda data:hashlib.sha256(data).hexdigest()
edits={
"runtime/vk_usnap.c":[
("""typedef struct {
    RcRegistryGpuCapture read;
    RcSourceRange *coverage;""",
"""enum { USNAP_DIAG_LIMIT = 128 };
typedef struct {
    uint64_t lo, hi;
    int disposition, keep;
} UsnapPlannedRange;
typedef struct {
    p_bind_buf binding[USNAP_DIAG_LIMIT];
    uint8_t inherited[USNAP_DIAG_LIMIT];
    UsnapPlannedRange range[USNAP_DIAG_LIMIT];
    uint32_t inputs, planned, unique, groups, raw_ranges;
    size_t inherited_count;
    int handles, phase, enabled, state, queued;
    uint64_t capture, reserved;
} UsnapInventoryTrace;

static _Thread_local UsnapInventoryTrace *usnap_inventory;

typedef struct {
    RcRegistryGpuCapture read;
    RcSourceRange *coverage;"""),
("""    ProducerObservation producer;
    // since the last summary""",
"""    ProducerObservation producer;
    UsnapInventoryTrace diagnostic;
    // since the last summary"""),
("""    uint64_t id, total, refused, ns;
    uint64_t alignment;
};""",
"""    uint64_t id, total, refused, ns;
    uint64_t alignment;
    UsnapInventoryTrace diagnostic;
};"""),
("""static VkResult collect_binding(const p_bind_buf *b, RcAdmissionVector *peak) {
""",
"""static VkResult collect_binding(const p_bind_buf *b, RcAdmissionVector *peak) {
    if (usnap_inventory && b->addr && b->size) {
        UsnapInventoryTrace *d = usnap_inventory;
        d->inputs++;
        uint32_t i = 0;
        while (i < d->unique && memcmp(&d->binding[i], b, sizeof *b)) ++i;
        if (i == d->unique && i < USNAP_DIAG_LIMIT) {
            d->binding[d->unique++] = *b;
            d->inherited[i] = d->phase;
        }
    }
"""),
("""    *source = retained;
    if (retained != SOURCE_RETAINED""",
"""    *source = retained;
    if (usnap_inventory) {
        uint32_t index = usnap_inventory->planned++;
        if (index < USNAP_DIAG_LIMIT)
            usnap_inventory->range[index] = (UsnapPlannedRange){lo, hi, retained, keep_refused};
    }
    if (retained != SOURCE_RETAINED"""),
("""    RP_CALL(RP_USNAP_GATHER_LOCK, plat_mutex_lock(&gather_lock));
    {
        RP_SCOPE(rp_gather, RP_USNAP_GATHER);""",
"""    RP_CALL(RP_USNAP_GATHER_LOCK, plat_mutex_lock(&gather_lock));
    if (rt_knob("PROBE_UBO_DISPOSITION", "0") == 1) {
        usnap_inventory = &t->diagnostic;
        t->diagnostic.capture = t->id;
        t->diagnostic.enabled = enabled;
        t->diagnostic.handles = inputs->nhandles;
        t->diagnostic.inherited_count = inputs->ninherited;
        t->diagnostic.phase = 1;
    }
    {
        RP_SCOPE(rp_gather, RP_USNAP_GATHER);"""),
("""        for (int i = 0; result == VK_SUCCESS && i < inputs->nhandles; i++)
            if (inputs->handles[i]) result = collect(nvn_op_first(inputs->handles[i]), 0, peak);
        RP_VALUE(RPK_REGIONS_IN, U.ncol);""",
"""        if (usnap_inventory) usnap_inventory->phase = 0;
        for (int i = 0; result == VK_SUCCESS && i < inputs->nhandles; i++)
            if (inputs->handles[i]) result = collect(nvn_op_first(inputs->handles[i]), 0, peak);
        if (usnap_inventory) usnap_inventory->raw_ranges = U.ncol;
        RP_VALUE(RPK_REGIONS_IN, U.ncol);"""),
("""        uint64_t hi;
        end = capture_group_end(first, U.ncol, 1, &hi);
        SourceRetainResult retained;""",
"""        uint64_t hi;
        end = capture_group_end(first, U.ncol, 1, &hi);
        if (usnap_inventory) usnap_inventory->groups++;
        SourceRetainResult retained;"""),
("""    plat_mutex_unlock(&gather_lock);
    t->ns = kern_now_ns() - start;""",
"""    usnap_inventory = NULL;
    plat_mutex_unlock(&gather_lock);
    t->ns = kern_now_ns() - start;"""),
("""    U.expected = t && t->enabled;
    if (!t || !t->nreg) {""",
"""    U.expected = t && t->enabled;
    U.diagnostic = t ? t->diagnostic : (UsnapInventoryTrace){0};
    U.diagnostic.state = t ? t->state : -1;
    U.diagnostic.queued = queued;
    U.diagnostic.reserved = t ? t->total : 0;
    if (!t || !t->nreg) {"""),
("""VkUsnapResolveResult vk_usnap_resolve_at(uint64_t addr, uint64_t n, uint64_t align, RcRegistryPosition read,
""",
"""typedef struct {
    const char *branch;
    VkUsnapResolveResult verdict;
    RcRegistryPosition read;
    uint64_t addr, bytes, offset;
    int region, result, evidence, memory_class, native_lookup;
} UsnapResolveTrace;
static _Thread_local UsnapResolveTrace usnap_decision;

static VkUsnapResolveResult usnap_trace_result(UsnapResolveTrace d, VkUsnapResolveResult result, const char *branch) {
    d.branch = branch;
    d.verdict = result;
    usnap_decision = d;
    return result;
}

void vk_usnap_diagnose_disposition(uint64_t addr, uint64_t bytes, uint64_t alignment,
                                   RcRegistryPosition read, VkUsnapResolveResult outcome) {
    static volatile int32_t seen;
    if (rt_knob("PROBE_UBO_DISPOSITION", "0") != 1 || plat_inc32(&seen) > 4) return;
    const UsnapResolveTrace d = usnap_decision;
    int exact = d.addr == addr && d.bytes == bytes && d.verdict == outcome &&
        !rc_registry_position_compare(read, d.read);
    const UsnapInventoryTrace *in = &U.diagnostic;
    rt_log("vk: uniform disposition %llu/%llu guest %#llx+%#llx align %llu outcome %d exact %d branch %s "
        "result %d evidence %d native lookup %d class %d off %#llx chosen region %d",
        (unsigned long long)read.scene, (unsigned long long)read.ordinal, (unsigned long long)addr,
        (unsigned long long)bytes, (unsigned long long)alignment, outcome, exact, exact ? d.branch : "prior-lookup-mismatch",
        d.result, d.evidence, d.native_lookup, d.memory_class, (unsigned long long)d.offset, d.region);
    rt_log("vk: uniform capture disposition fence %llu generation %llu capture %llu adopted %llu expected %d on %d state %d queued %d arena %p "
        "producer %llu intervals %u handles %d inherited %llu inputs %u unique %u raw %u groups %u planned %u admitted regions %d bytes %#llx",
        (unsigned long long)U.fence, (unsigned long long)U.gen, (unsigned long long)in->capture,
        (unsigned long long)U.capture, U.expected, U.on, in->state, in->queued, (void *)U.arena,
        (unsigned long long)U.producer.read.id, U.producer.count, in->handles, (unsigned long long)in->inherited_count,
        in->inputs, in->unique, in->raw_ranges, in->groups, in->planned, U.nreg, (unsigned long long)in->reserved);
    uint64_t end = addr + bytes;
    if (!bytes || end <= addr) return;
    for (uint32_t i = 0; i < in->unique; ++i) {
        const p_bind_buf *b = &in->binding[i];
        if (b->addr >= end || b->size > UINT64_MAX - b->addr || b->addr + b->size <= addr) continue;
        rt_log("vk: uniform input inventoried stage %d slot %d guest %#llx+%#llx inherited %u",
            b->stage, b->index, (unsigned long long)b->addr, (unsigned long long)b->size, in->inherited[i]);
    }
    for (uint32_t i = 0; i < in->planned && i < USNAP_DIAG_LIMIT; ++i) {
        const UsnapPlannedRange *p = &in->range[i];
        if (p->lo >= end || p->hi <= addr) continue;
        rt_log("vk: uniform input planned guest %#llx..%#llx source retention %d keep refused %d",
            (unsigned long long)p->lo, (unsigned long long)p->hi, p->disposition, p->keep);
    }
    uint32_t printed = 0;
    for (int i = 0; i < U.nreg && printed < 8; ++i) {
        const Reg *p = &U.reg[i];
        if ((i < d.region - 1 || i > d.region + 1) && (p->lo >= end || p->hi <= addr)) continue;
        ++printed;
        rt_log("vk: uniform input adopted region %d guest %#llx..%#llx unavailable %d offset %#llx mapping %p import %p",
            i, (unsigned long long)p->lo, (unsigned long long)p->hi, p->unavailable,
            (unsigned long long)p->off, (void *)p->mapping, (void *)p->import);
    }
    if (!exact || d.region < 0 || d.region >= U.nreg || !U.reg[d.region].mapping) return;
    uint32_t count = 0;
    const RcInterval *m = mem_backing_intervals(U.reg[d.region].mapping, &count);
    for (uint32_t i = 0, printed = 0; i < count && printed < 8; ++i) {
        uint64_t lo = m[i].address > addr ? m[i].address : addr;
        uint64_t hi = m[i].address + m[i].range.size < end ? m[i].address + m[i].range.size : end;
        if (hi <= lo) continue;
        ++printed;
        RcSourceRange normalized = {m[i].range.backing, m[i].range.offset + lo - m[i].address, hi - lo};
        RcRegistryReadBlocker blocker;
        int blocked = rc_registry_diagnose_read_blocker(rc_registry_runtime(), normalized, read, &blocker);
        rt_log("vk: uniform normalized interval %llu:%#llx+%#llx mapping %llu blocker %d reason %s %llu/%llu range %llu:%#llx+%#llx state %u kind %u guard %u",
            (unsigned long long)normalized.backing, (unsigned long long)normalized.offset, (unsigned long long)normalized.size,
            (unsigned long long)m[i].mapping, blocked, blocked ? rc_registry_diagnostic_name(blocker.reason) : "",
            (unsigned long long)(blocked ? blocker.sample.position.scene : 0),
            (unsigned long long)(blocked ? blocker.sample.position.ordinal : 0),
            (unsigned long long)(blocked ? blocker.sample.range.backing : 0),
            (unsigned long long)(blocked ? blocker.sample.range.offset : 0),
            (unsigned long long)(blocked ? blocker.sample.range.size : 0),
            blocked ? blocker.sample.state : 0, blocked ? blocker.sample.kind : 0,
            blocked ? blocker.guard_reason : 0);
    }
}

VkUsnapResolveResult vk_usnap_resolve_at(uint64_t addr, uint64_t n, uint64_t align, RcRegistryPosition read,
"""),
("""    if (lease) *lease = (VkUsnapLease){0};
    if (!addr || !n || n > UINT64_MAX - addr) return VK_USNAP_RESOLVE_UNAVAILABLE;
    if (!align) return VK_USNAP_RESOLVE_ALIGNMENT;
    if (!U.expected) return VK_USNAP_RESOLVE_NATIVE_ONLY;""",
"""    if (lease) *lease = (VkUsnapLease){0};
    UsnapResolveTrace d = {.read = read, .addr = addr, .bytes = n, .region = -1, .result = -1,
                           .evidence = -1, .memory_class = -1};
    if (!addr || !n || n > UINT64_MAX - addr) return usnap_trace_result(d, VK_USNAP_RESOLVE_UNAVAILABLE, "invalid-range");
    if (!align) return usnap_trace_result(d, VK_USNAP_RESOLVE_ALIGNMENT, "invalid-alignment");
    if (!U.expected) return usnap_trace_result(d, VK_USNAP_RESOLVE_NATIVE_ONLY, "snapshot-not-expected");"""),
("""    if (i >= U.nreg || addr + n <= U.reg[i].lo) {
        VkMemSpan span;
        if (nvn_gpu_only(addr) || (vk_mem_lookup(addr, n, &span) && (span.alloc || span.cls == VK_MCLS_DEVICE)))
            return VK_USNAP_RESOLVE_NATIVE_ONLY;
        return VK_USNAP_RESOLVE_UNAVAILABLE;
    }
    const Reg *r = &U.reg[i];
    if (addr < r->lo || addr + n > r->hi) return VK_USNAP_RESOLVE_UNAVAILABLE;
    if (r->unavailable) return r->unavailable;
    uint64_t off = r->off + (addr - r->lo);
    if (off % align) return VK_USNAP_RESOLVE_ALIGNMENT;
    RcRegistryGpuReadEvidence evidence;
    RcRegistryResult result = region_permission(r, addr, n, read, &evidence);
    if (result == RC_REGISTRY_CAPACITY) return VK_USNAP_RESOLVE_NO_CAPACITY;
    if (evidence == RC_GPU_CAPTURE_EARLIER_BUFFER) return VK_USNAP_RESOLVE_ORDERED_PRODUCER;
    if (evidence == RC_GPU_CAPTURE_EARLIER_VISIBLE) return VK_USNAP_RESOLVE_SOURCE_ADVANCED;
    if (result == RC_REGISTRY_STALE) return VK_USNAP_RESOLVE_MAPPING_STALE;
    if (result != RC_REGISTRY_OK || !U.arena) return VK_USNAP_RESOLVE_UNAVAILABLE;""",
"""    d.region = i;
    if (i >= U.nreg || addr + n <= U.reg[i].lo) {
        VkMemSpan span;
        if (nvn_gpu_only(addr)) return usnap_trace_result(d, VK_USNAP_RESOLVE_NATIVE_ONLY, "gpu-only");
        d.native_lookup = vk_mem_lookup(addr, n, &span);
        if (d.native_lookup) {
            d.memory_class = span.cls;
            d.offset = span.offset;
            if (span.alloc || span.cls == VK_MCLS_DEVICE)
                return usnap_trace_result(d, VK_USNAP_RESOLVE_NATIVE_ONLY, "native-outside-snapshot");
        }
        return usnap_trace_result(d, VK_USNAP_RESOLVE_UNAVAILABLE, "no-captured-region");
    }
    const Reg *r = &U.reg[i];
    if (addr < r->lo || addr + n > r->hi) return usnap_trace_result(d, VK_USNAP_RESOLVE_UNAVAILABLE, "partial-captured-region");
    if (r->unavailable) return usnap_trace_result(d, r->unavailable, "recorded-region-refusal");
    uint64_t off = r->off + (addr - r->lo);
    d.offset = off;
    if (off % align) return usnap_trace_result(d, VK_USNAP_RESOLVE_ALIGNMENT, "captured-offset-alignment");
    RcRegistryGpuReadEvidence evidence;
    RcRegistryResult result = region_permission(r, addr, n, read, &evidence);
    d.result = result;
    d.evidence = evidence;
    if (result == RC_REGISTRY_CAPACITY) return usnap_trace_result(d, VK_USNAP_RESOLVE_NO_CAPACITY, "permission-capacity");
    if (evidence == RC_GPU_CAPTURE_EARLIER_BUFFER) return usnap_trace_result(d, VK_USNAP_RESOLVE_ORDERED_PRODUCER, "earlier-buffer");
    if (evidence == RC_GPU_CAPTURE_EARLIER_VISIBLE) return usnap_trace_result(d, VK_USNAP_RESOLVE_SOURCE_ADVANCED, "earlier-visible");
    if (result == RC_REGISTRY_STALE) return usnap_trace_result(d, VK_USNAP_RESOLVE_MAPPING_STALE, "permission-stale");
    if (result != RC_REGISTRY_OK || !U.arena) return usnap_trace_result(d, VK_USNAP_RESOLVE_UNAVAILABLE,
        result != RC_REGISTRY_OK ? "region-permission" : "no-native-arena");""")
],
"runtime/vk_exec_draw.c":[
("""    // An earlier producer classification does not prove this particular native provider has the whole input.
    uniform_input_refused(ex, required, status);""",
"""    // An earlier producer classification does not prove this particular native provider has the whole input.
    if (required && rt_knob("PROBE_UBO_DISPOSITION", "0") == 1) {
        void vk_usnap_diagnose_disposition(uint64_t, uint64_t, uint64_t, RcRegistryPosition, VkUsnapResolveResult);
        rt_log("vk: uniform refusing program %llu stage %d cbuf %d binding guest %#llx+%#llx",
               (unsigned long long)(ex->prog ? ex->prog->serial : 0), stage, slot,
               (unsigned long long)addr, (unsigned long long)size);
        vk_usnap_diagnose_disposition(addr, size, alignment, read, status);
    }
    uniform_input_refused(ex, required, status);""")
]}
files,diffs={},[]
for n,items in edits.items():
    before=(frozen/n).read_bytes()
    assert sha(before)==cap["worktree_paths"][n]
    now=before.decode().replace("\r\n","\n")
    for a,b in items:
        assert now.count(a)==1,(n,a[:50],now.count(a))
        now=now.replace(a,b)
    if b"\r\n" in before:now=now.replace("\n","\r\n")
    p=dest/"archive-overlay"/n
    p.parent.mkdir(parents=True,exist_ok=True)
    after=now.encode()
    p.write_bytes(after)
    files[n]={"original":sha(before),"result":sha(after),"payload":str(p)}
    diffs.extend(difflib.unified_diff(before.decode().splitlines(keepends=True),now.splitlines(keepends=True),"a/"+n,"b/"+n))
patch="".join(diffs).encode()
(dest/"reviewed.patch").write_bytes(patch)
j={"label":"Diagnose exact required uniform snapshot inventory, adoption and read disposition without relaxing guards",
   "chain":[{"directory":base.name,"exe_sha256":checked["exe_sha256"],"archive_sha256":checked["archive_sha256"]}],
   "files":files,"recompile":sorted(files),"patch":"reviewed.patch","patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(j,indent=2)+"\n")
for n in ("fg_companion.py","resource-path-game-stage.json"):shutil.copy2(base/n,dest/n)
p=(base/"run_correctness.py").read_text()
anchor='    if no_pipe_prebuild:\n        settings["PIPE_PREBUILD"] = "0"\n'
assert p.count(anchor)==1
p=p.replace(anchor,'    settings["PROBE_UBO_DISPOSITION"] = "1"\n'+anchor)
(dest/"run_correctness.py").write_text(p)
print(dest,j["patch_sha256"])

