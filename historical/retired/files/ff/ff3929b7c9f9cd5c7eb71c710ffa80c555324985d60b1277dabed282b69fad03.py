import difflib,hashlib,json,pathlib,shutil
root=pathlib.Path.cwd().resolve()
base=root/"build/next-joint-foundation-wide"
frozen=pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/base.name/"worktree-frozen"
dest=root/"build/diagnostic-next7-shared-required-pressure"
dest.mkdir(exist_ok=True)
capture=json.loads((base/"live-capture.json").read_text())
verified=json.loads((base/"checkpoint-verification.json").read_text())
fixture=pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-physical-pressure/fixture-shared.c")
h=lambda b:hashlib.sha256(b).hexdigest()
replacements={
"runtime/resource_core_budget.c":[
("""static uint64_t from_mb(double mb) {""",
"""static uint64_t probe_heap_caps[RC_BUDGET_GPU_HEAPS];

void resource_core_probe_heap_cap(uint32_t heap, uint64_t bytes) {
    if (heap >= RC_BUDGET_GPU_HEAPS) return;
    __atomic_store_n(&probe_heap_caps[heap], bytes, __ATOMIC_RELEASE);
    resource_core_budget_refresh();
}

static uint64_t from_mb(double mb) {"""),
("""            out->free.amount[d] = budgets.heapUsage[h] < budgets.heapBudget[h]
                ? budgets.heapBudget[h] - budgets.heapUsage[h] : 0;""",
"""            out->free.amount[d] = budgets.heapUsage[h] < budgets.heapBudget[h]
                ? budgets.heapBudget[h] - budgets.heapUsage[h] : 0;
            // Scoped native probe only. Retain the real physical ceiling and update the injected allowance
            // solely from measured occupied bytes, never from a provider's pending-reclaim estimate.
            uint64_t cap = __atomic_load_n(&probe_heap_caps[h], __ATOMIC_ACQUIRE);
            if (cap && cap < out->total.amount[d]) {
                VmaBudget live[VK_MAX_MEMORY_HEAPS];
                vmaGetHeapBudgets(c->vma, live);
                uint64_t used = live[h].statistics.blockBytes;
                uint64_t free = used < cap ? cap - used : 0;
                out->total.amount[d] = cap;
                if (free < out->free.amount[d]) out->free.amount[d] = free;
            }""")],
"runtime/vk_texture.c":[
("""uint64_t vk_texture_restore_probe_count(void) {""",
"""int vk_texture_probe_pressure_cold(const tex_t *t) {
    lock();
    TexKey key;
    make_key(t, &key);
    Tex *e = nvn_hm_get(&by_key, &key);
    int cold = e && e->t.serial == t->serial && e->source_canonical && e->material &&
               e->material->provider && !e->pub.image && !e->material->resident.image;
    unlock();
    return cold;
}

uint64_t vk_texture_restore_probe_count(void) {"""),
("""// defer_init: the caller records the image's first transition""",
"""static uint64_t probe_pressure_dedicated_addr;
void vk_texture_probe_pressure_dedicated(uint64_t addr) {
    __atomic_store_n(&probe_pressure_dedicated_addr, addr, __ATOMIC_RELEASE);
}

// defer_init: the caller records the image's first transition"""),
("""    if (!img && tex_mirrored(t) && samples == 1) {""",
"""    int probe_dedicated = k->addr && k->addr == __atomic_load_n(&probe_pressure_dedicated_addr, __ATOMIC_ACQUIRE);
    if (!img && tex_mirrored(t) && samples == 1 && !probe_dedicated) {"""),
("""        VkResult r = vma_image_mode(c, &ci, &e->ik, &img, &e->alloc, !pool_ctx, "texture", capacity_failure);""",
"""        VkResult r;
        if (probe_dedicated) {
            const VmaAllocationCreateInfo placement = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT, .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
            r = texture_image_allocate(c, &ci, &placement, &img, &e->alloc, !pool_ctx, "pressure texture", capacity_failure);
        } else {
            r = vma_image_mode(c, &ci, &e->ik, &img, &e->alloc, !pool_ctx, "texture", capacity_failure);
        }""")],
"runtime/vk_exec_probe.c":[
('#include "vk_exec.h"','#include "vk_exec.h"\n#include "resource_core_vma.h"'),
('static int test_graphics_device_pointer(const GfxBackend *b, uint8_t *guest) {',
 fixture.read_text()+'\nstatic int test_graphics_device_pointer(const GfxBackend *b, uint8_t *guest) {'),
('    if (current_alias_only) {\n        bad = test_current_image_alias',
 '    const int pressure_only = rt_knob("PROBE_RESOURCE_PRESSURE", "0") == 1;\n'
 '    if (pressure_only) {\n        bad = test_resource_pressure(b, guest);\n'
 '    } else if (current_alias_only) {\n        bad = test_current_image_alias'),
('    if (current_alias_only) {\n        printf("probe-vkexec: current image alias',
 '    if (pressure_only) {\n'
 '        printf("probe-vkexec: scoped native pressure %s (%ld validation errors)\\n", bad || errors ? "FAILED" : "passed", errors);\n'
 '        return !!(bad || errors);\n    }\n'
 '    if (current_alias_only) {\n        printf("probe-vkexec: current image alias')
]
}
changes,diffs={},[]
for n,rows in replacements.items():
    before=(frozen/n).read_bytes()
    assert h(before)==capture["worktree_paths"][n]
    s=before.decode().replace("\r\n","\n")
    for a,b in rows:
        assert s.count(a)==1,(n,a[:40],s.count(a))
        s=s.replace(a,b)
    if b"\r\n" in before:s=s.replace("\n","\r\n")
    after=s.encode()
    payload=dest/"archive-overlay"/n
    payload.parent.mkdir(parents=True,exist_ok=True)
    payload.write_bytes(after)
    changes[n]={"original":h(before),"result":h(after),"payload":str(payload)}
    diffs.extend(difflib.unified_diff(before.decode().splitlines(keepends=True),s.splitlines(keepends=True),"a/"+n,"b/"+n))
patch="".join(diffs).encode()
(dest/"reviewed.patch").write_bytes(patch)
j={"label":"Actual shared required capacity service, physically retired charged image and same-buffer admission retry",
   "chain":[{"directory":base.name,"exe_sha256":verified["exe_sha256"],"archive_sha256":verified["archive_sha256"]}],
   "files":changes,"recompile":sorted(changes),"patch":"reviewed.patch","patch_sha256":h(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(j,indent=2)+"\n")
for n in ("terminal_report.py","run_correctness.py","fg_companion.py","resource-path-game-stage.json"):shutil.copy2(base/n,dest/n)
s=(base/"run_probe.py").read_text()
changes=[
('parser.add_argument("--disable-ngx", action="store_true")','parser.add_argument("--disable-ngx", action="store_true")\nparser.add_argument("--resource-pressure", action="store_true")'),
('    ("present-only",','    ("resource-pressure", options.resource_pressure, "PROBE_RESOURCE_PRESSURE", "probe-vkexec: scoped native pressure passed"),\n    ("present-only",'),
('if options.bc_only:','if options.resource_pressure:\n    settings["FEEDBACK"] = "0"\nif options.bc_only:'),
('        if options.graphics_device_pointer:',
 '        if options.resource_pressure:\n'
 '            meta["native_checks_passed"] &= ("refused native request" in text and "measured native giveback" in text and\n'
 '                "same allocation admitted, held VkImage" in text and "2048 recovered/held pixels" in text and\n                "shared required allocation service used exact refused peak" in text and\n                "one ordered exact cold restoration of the unchanged registered source" in text)\n'
 '        if options.graphics_device_pointer:')
]
for a,b in changes:
    assert s.count(a)==1,a
    s=s.replace(a,b)
(dest/"run_probe.py").write_text(s)
print(dest,j["patch_sha256"])

