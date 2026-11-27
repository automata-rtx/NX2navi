"""Retire compute pipeline handles after their recording owners release them."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-prewarm-ownership'
PARENT_SHA = '79fab347efbc00a69affef4c8d4a2fba46ac5910fd0044b0a875ffddcb675ebd'
helpers = runpy.run_path(str(PARENT / 'compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))


def pipeline(text):
    text = replace(text, '    uint8_t used;                      // compute: a dispatch of this run asked for it (vk_pipeline_compute)',
        '''    uint32_t compute_uses;            // transient callers and distinct recording owners
    uint8_t compute_evicted, compute_pinned;
    uint8_t used;                      // compute: its immutable metadata has escaped''')
    text = replace(text, '''// Startup and background results stay optional until a caller can take the VkPipeline
// or its descriptor information. The hash and idle-list transitions share P.lock.
static void idle_compute_publish(Pipe *pipe, int demanded) {
    pipe->pre = 1;
    if (demanded) return;''', '''// An idle handle has no transient caller or recording owner. The hash, usage count and
// idle-list transitions share P.lock.
static void idle_compute_push(Pipe *pipe) {''')
    text = replace(text, 'static void idle_compute_adopt(Pipe *pipe) {',
        '''static void idle_compute_publish(Pipe *pipe, int demanded) {
    pipe->pre = 1;
    if (!demanded) idle_compute_push(pipe);
}

static void idle_compute_adopt(Pipe *pipe) {''')
    text = replace(text, '''    Pipe *retired[RETIRE_LIMIT];''',
        '''    struct { VkPipeline pipeline; Pipe *metadata; } retired[RETIRE_LIMIT];''')
    text = replace(text, '''            Pipe **slot = &pipes[pipe->hash % PIPE_BUCKETS];
            while (*slot && *slot != pipe) slot = &(*slot)->next;
            if (*slot != pipe || pipe->used || pipe->building || !pipe->info.pipeline)
                rt_fatal("vk_pipeline: invalid dormant compute pipeline");
            *slot = pipe->next;
            idle_compute_adopt(pipe);
            retired[count++] = pipe;''', '''            if (pipe->compute_uses || pipe->compute_pinned || pipe->building || !pipe->info.pipeline)
                rt_fatal("vk_pipeline: invalid idle compute pipeline");
            idle_compute_adopt(pipe);
            retired[count].pipeline = pipe->info.pipeline;
            retired[count++].metadata = pipe->used ? NULL : pipe;
            if (pipe->used) {
                // Descriptor memos reference the immutable key, layout and binding metadata.
                // Leave that identity published and let demand recreate its native handle.
                pipe->info.pipeline = VK_NULL_HANDLE;
                pipe->compute_evicted = 1;
            } else {
                Pipe **slot = &pipes[pipe->hash % PIPE_BUCKETS];
                while (*slot && *slot != pipe) slot = &(*slot)->next;
                if (*slot != pipe) rt_fatal("vk_pipeline: idle compute pipeline missing from cache");
                *slot = pipe->next;
            }''')
    text = replace(text, '''        vkDestroyPipeline(device, retired[i]->info.pipeline, NULL);
        free(retired[i]->bindings);
        free(retired[i]);''', '''        vkDestroyPipeline(device, retired[i].pipeline, NULL);
        Pipe *metadata = retired[i].metadata;
        if (metadata) {
            free(metadata->bindings);
            free(metadata);
        }''')
    text = replace(text, '''VkPipeline vk_pipeline_compute(const GfxShader *cs, const VkPipeInfo **info) {
    if (info) *info = NULL;''', '''VkPipeline vk_pipeline_compute_acquire(const GfxShader *cs, const VkPipeInfo **info, VkComputePipelineUse **use) {
    if (info) *info = NULL;
    if (use) *use = NULL;''')
    text = replace(text, '''    double w0 = !p && cs_flight_has(cs) ? now_ms() : 0;
    int bg = 0;
    while (!p && cs_flight_has(cs))''', '''    double w0 = (!p || p->compute_evicted) && cs_flight_has(cs) ? now_ms() : 0;
    int bg = 0;
    while ((!p || p->compute_evicted) && cs_flight_has(cs))''')
    text = replace(text, '''    if (p) {
        P.stats.hits++;
    } else {
        const char *why = NULL;
        Bindings B = {0};
        Layout *l = compute_layout(cs, &B, &why);''', '''    if (p && !p->compute_evicted) {
        P.stats.hits++;
    } else {
        const char *why = NULL;
        Bindings B = {0};
        const Layout *l = p ? p->lay : compute_layout(cs, &B, &why);''')
    text = replace(text, '''        if ((p = pipe_find(&k, sizeof k, h))) {   // another thread added it meanwhile (no flight slot was free)''',
        '''        p = pipe_find(&k, sizeof k, h);
        if (p && !p->compute_evicted) {   // another thread added it meanwhile (no flight slot was free)''')
    text = replace(text, '''            p = pipe_add(&k, sizeof k, h, pipe, l, l ? &B : NULL, VK_PIPELINE_BIND_POINT_COMPUTE, 0);
        }
    }
    if (p && !p->used) {
        // Descriptor information and handles may remain in recorded parts. Once exposed, the result
        // follows the existing device-idle lifetime and is never reclaimed by startup admission.
        idle_compute_adopt(p);
        p->used = 1;
        CF.pre_used += p->pre;
        if (p->info.pipeline) cu_note(cs);
    }
    plat_mutex_unlock(&P.lock);
    if (!p) return VK_NULL_HANDLE;
    if (info) *info = &p->info;
    return p->info.pipeline;
}''', '''            if (p && pipe) {
                p->info.pipeline = pipe;
                p->compute_evicted = 0;
                p->native_output_recipe = pipe == native_output_pipe ? (uint8_t)native_output_compute_recipe : 0;
            } else if (!p) {
                p = pipe_add(&k, sizeof k, h, pipe, l, l ? &B : NULL, VK_PIPELINE_BIND_POINT_COMPUTE, 0);
                if (!p && pipe) vkDestroyPipeline(P.device, pipe, NULL);
            }
        }
    }
    const VkPipeline pipe = p ? p->info.pipeline : VK_NULL_HANDLE;
    if (p && !p->used) {
        p->used = 1;
        CF.pre_used += p->pre;
        if (pipe) cu_note(cs);
    }
    if (pipe) {
        idle_compute_adopt(p);
        if (use) {
            if (p->compute_uses == UINT32_MAX) rt_fatal("vk_pipeline: compute use count exhausted");
            p->compute_uses++;
            *use = p;
        } else p->compute_pinned = 1; // Legacy diagnostic callers keep the raw handle until device idle.
    }
    if (p && info) *info = &p->info;
    plat_mutex_unlock(&P.lock);
    return pipe;
}

VkPipeline vk_pipeline_compute(const GfxShader *cs, const VkPipeInfo **info) {
    return vk_pipeline_compute_acquire(cs, info, NULL);
}

void vk_pipeline_compute_retain(VkComputePipelineUse *use) {
    plat_mutex_lock(&P.lock);
    if (!use->compute_uses || use->compute_uses == UINT32_MAX)
        rt_fatal("vk_pipeline: invalid recording use");
    use->compute_uses++;
    plat_mutex_unlock(&P.lock);
}

void vk_pipeline_compute_release(VkComputePipelineUse **lease) {
    VkComputePipelineUse *use = *lease;
    if (!use) return;
    *lease = NULL;
    int idle = 0;
    plat_mutex_lock(&P.lock);
    // Shutdown owns all remaining handles after device idle. Late scene cleanup needs no Pipe pointer there.
    if (P.ready && !__atomic_load_n(&pipe_budget_stopping, __ATOMIC_ACQUIRE)) {
        if (!use->compute_uses) rt_fatal("vk_pipeline: compute use released twice");
        idle = !--use->compute_uses && !use->compute_pinned;
        if (idle) idle_compute_push(use);
    }
    plat_mutex_unlock(&P.lock);
    if (idle) resource_core_budget_progress();
}''')
    return replace(text, '''// evicted once acquired), layouts, stage libraries, the job queues and the pipeline-keys.bin set.''',
        '''// evicted while in use), layouts, stage libraries, the job queues and the pipeline-keys.bin set.''')


def draw(text):
    text = replace(text, '''    void *regular_arena;
    uint64_t regular_capture, regular_owner;
} CbRes;''', '''    void *regular_arena;
    uint64_t regular_capture, regular_owner;
    VkComputePipelineUse **compute;
    int ncompute, ccompute;
} CbRes;''')
    text = replace(text, '''    vk_regular_snapshot_release(r->regular_arena);''', '''    for (int i = 0; i < r->ncompute; i++) vk_pipeline_compute_release(&r->compute[i]);
    free(r->compute);
    r->compute = NULL;
    r->ncompute = r->ccompute = 0;
    vk_regular_snapshot_release(r->regular_arena);''')
    text = replace(text, '''static const DescriptorPacket *descriptor_packet(VkExec *ex, const VkDescSlot *data, uint32_t bytes) {''',
        '''static void compute_recording_use(VkExec *ex, VkComputePipelineUse *use) {
    CbRes *r = cb_res(ex);
    // Keep one reference per native handle in this owner, even when many dispatches bind it.
    for (int i = r->ncompute; i > 0; i--)
        if (r->compute[i - 1] == use) return;
    if (r->ncompute == r->ccompute) r->compute = grow(r->compute, &r->ccompute, sizeof *r->compute);
    vk_pipeline_compute_retain(use);
    r->compute[r->ncompute++] = use;
}

static const DescriptorPacket *descriptor_packet(VkExec *ex, const VkDescSlot *data, uint32_t bytes) {''')
    text = replace(text, '''    if (ok && !vk_pipeline_compute(e->cs_mesh, &info)) ok = 0, snprintf(err, sizeof err, "the mesh stage's compute pipeline failed");
    if (ok && e->ts && !vk_pipeline_compute(e->cs_task, &info)) ok = 0, snprintf(err, sizeof err, "the task stage's compute pipeline failed");''',
        '''    VkComputePipelineUse *compute_use = NULL;
    if (ok && !vk_pipeline_compute_acquire(e->cs_mesh, &info, &compute_use))
        ok = 0, snprintf(err, sizeof err, "the mesh stage's compute pipeline failed");
    vk_pipeline_compute_release(&compute_use);
    if (ok && e->ts && !vk_pipeline_compute_acquire(e->cs_task, &info, &compute_use))
        ok = 0, snprintf(err, sizeof err, "the task stage's compute pipeline failed");
    vk_pipeline_compute_release(&compute_use);''')
    old = '    VkPipeline p = RWT_CALL(RWT_STAGE_PIPELINE, vk_pipeline_compute(cs, &info));'
    assert text.count(old) == 3
    text = text.replace(old, '''    VkComputePipelineUse *compute_use __attribute__((cleanup(vk_pipeline_compute_release))) = NULL;
    VkPipeline p = RWT_CALL(RWT_STAGE_PIPELINE, vk_pipeline_compute_acquire(cs, &info, &compute_use));''')
    old = '    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_COMPUTE, p);'
    assert text.count(old) == 3
    return text.replace(old, '''    compute_recording_use(ex, compute_use);
    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_COMPUTE, p);''')


def header(text):
    anchor = 'VkPipeline vk_pipeline_compute(const GfxShader *cs, const VkPipeInfo **info);'
    return replace(text, anchor, anchor + '''
// Callers acquire before using the handle and retain one reference per recording owner.
// Descriptor layout and binding metadata keep their identity after the handle is evicted.
typedef struct Pipe VkComputePipelineUse;
VkPipeline vk_pipeline_compute_acquire(const GfxShader *, const VkPipeInfo **, VkComputePipelineUse **);
void vk_pipeline_compute_retain(VkComputePipelineUse *);
void vk_pipeline_compute_release(VkComputePipelineUse **);''')


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    payloads = {}
    with ZipFile(archive) as bundle:
        for filename, transform in [('vk_pipeline.c', pipeline), ('vk_exec_draw.c', draw), ('vk.h', header)]:
            name = 'runtime/' + filename
            raw = bundle.read(name) if name in bundle.namelist() else (PARENT / 'baseline-b1571647' / name).read_bytes()
            assert digest(raw) == effective[name]
            payloads[name] = transform(raw.decode()).encode()
    composition = {'parent_exe_sha256': PARENT_SHA, 'composer_sha256': digest(Path(__file__).read_bytes()),
                   'effective_lane_sha256': {name: digest(data) for name, data in payloads.items()}}
    token = digest(json.dumps(composition, sort_keys=True).encode())[:16]
    lane = HERE / 'integrated-inputs' / token
    for name, data in payloads.items():
        path = lane / 'lane' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.exists():
            assert path.read_bytes() == data
        else:
            path.write_bytes(data)
    write(lane / 'composition.json', composition)
    write(lane / 'lane.json', {'layout_changes': False, 'files': list(payloads)})

    recipe = (PARENT / 'build_candidate.py').read_text(encoding='utf8')
    settings = {'PART_PARENT': f'OUT.parent / {PARENT.name!r}', 'PART_SHA': repr(proof['sha256']),
                'PART_INPUT': repr(proof['input_manifest_sha256']), 'PART_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-b1571647"\n',
        ''.join(f'{name} = {value}\n' for name, value in settings.items()) + 'BASELINE = OUT / "baseline-79fab347"\n')
    for old, new in [('with ZipFile(WARM_PARENT /', 'with ZipFile(PART_PARENT /'),
                     ('check_runnable(WARM_PARENT, WARM_SHA)', 'check_runnable(PART_PARENT, PART_SHA)'),
                     ('"exe_sha256": WARM_SHA, "inputs"', '"exe_sha256": PART_SHA, "inputs"'),
                     ('"parent_exe_sha256": WARM_SHA,', '"parent_exe_sha256": PART_SHA,'),
                     ('"parent": WARM_SHA,', '"parent": PART_SHA,'),
                     ('baseline {WARM_SHA[:8]}', 'baseline {PART_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_pipeline.c'}", "NATIVE_UNITS = {'vk_exec_draw.c', 'vk_pipeline.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n',
        '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PART_PARENT,
        PART_SHA, PART_INPUT, PART_ARCHIVE, WARM_SHA)
    control = previous["baseline_link_control"]
''')
    recipe = replace(recipe, 'NATIVE_PRIVATE = {\n', 'NATIVE_PRIVATE = {\n    "runtime/vk.h",\n')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
