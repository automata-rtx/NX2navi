"""Retire superseded fast graphics pipelines using the ordinary recording owner."""

import json
from pathlib import Path
import re
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-d32-transfer-custody'
PARENT_SHA = '972d3ee1f548959a2020f61be2406a1d43b8413073cef5a4c58f3b2f99f9c5c3'
helpers = runpy.run_path(str(PARENT / 'compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))


def use_names(text):
    return (text.replace('VkComputePipelineUse', 'VkPipelineUse')
            .replace('vk_pipeline_compute_retain', 'vk_pipeline_use_retain')
            .replace('vk_pipeline_compute_release', 'vk_pipeline_use_release'))


def header(text):
    text = use_names(text)
    return replace(text, 'void vk_pipeline_use_release(VkPipelineUse **);', '''void vk_pipeline_use_release(VkPipelineUse **);
VkPipeline vk_pipeline_graphics_acquire(const VkPipeState *, const VkPipeInfo **, int *, uint32_t, VkPipelineUse **);
VkPipeline vk_pipeline_graphics_memo_acquire(const VkPipeInfo *, VkPipelineUse **);''')


def pipeline(text):
    text = use_names(text)
    text = replace(text, 'lib_fail, swaps, slow, pre_used[4]', 'lib_fail, swaps, fast_retired, slow, pre_used[4]')
    text = replace(text, '    uint32_t compute_uses;            // transient callers and distinct recording owners', '''    VkPipeline fast_identity;        // published once, including after the fast handle is freed
    uint32_t fast_uses;
    uint8_t fast_pinned;
    uint32_t compute_uses;            // transient callers and distinct recording owners''')
    anchor = '''// An idle handle has no transient caller or recording owner. The hash, usage count and
// idle-list transitions share P.lock.
static void idle_compute_push(Pipe *pipe) {'''
    text = replace(text, anchor, '''// Graphics publishes a fast handle once. P.lock serializes its replacement and references.
static void graphics_fast_publish(Pipe *p, VkPipeline pipe) {
    p->fast = pipe;
    __atomic_store_n(&p->fast_identity, pipe, __ATOMIC_RELEASE);
    __atomic_store_n(&p->info.pipeline, pipe, __ATOMIC_RELEASE);
}

static int graphics_fast_retire(Pipe *p) {
    if (!p->fast || p->info.pipeline == p->fast || p->fast_uses || p->fast_pinned) return 0;
    vkDestroyPipeline(P.device, p->fast, NULL);
    p->fast = VK_NULL_HANDLE;
    P.g.fast_retired++;
    return 1;
}

static void graphics_finish_locked(Pipe *p, VkPipeline pipe) {
    if (!pipe && p->fast) return;
    __atomic_store_n(&p->info.pipeline, pipe, __ATOMIC_RELEASE);
    if (pipe && p->fast) {
        P.g.swaps++;
        graphics_fast_retire(p);
    }
}

static void graphics_fast_claim(Pipe *p, VkPipeline pipeline, VkPipelineUse **use) {
    if (!p || !pipeline || p->fast != pipeline) return;
    if (!use) {
        // Legacy callers may retain a raw graphics handle across multiple recording parts.
        p->fast_pinned = 1;
        return;
    }
    if (p->fast_uses == UINT32_MAX) rt_fatal("vk_pipeline: graphics use count exhausted");
    p->fast_uses++;
    *use = p;
}

''' + anchor)
    for old, new in [('p->fast = p->info.pipeline = f, P.g.wlinks++, P.g.flinks++;',
                      'graphics_fast_publish(p, f), P.g.wlinks++, P.g.flinks++;'),
                     ('j->p->fast = j->p->info.pipeline = f, P.g.wlinks++;',
                      'graphics_fast_publish(j->p, f), P.g.wlinks++;')]:
        text = replace(text, old, new)
    assert text.count('p->fast = p->info.pipeline = f;') == 2
    text = text.replace('p->fast = p->info.pipeline = f;', 'graphics_fast_publish(p, f);')
    for indent in ('    ', '        '):
        text = replace(text, indent + '''if (pipe || !j->p->fast) j->p->info.pipeline = pipe;   // a failed optimised build keeps the fast-linked one
''' + indent + '''ready_note(j->p, 0);
''' + indent + '''if (pipe && j->p->fast) P.g.swaps++;''', indent + '''graphics_finish_locked(j->p, pipe);
''' + indent + '''ready_note(j->p, 0);''')
    text = replace(text, '''static VkPipeline graphics(const VkPipeState *s, const VkPipeInfo **info, int async, int *pending, uint32_t wait_ms) {
    if (info) *info = NULL;''', '''static VkPipeline graphics(const VkPipeState *s, const VkPipeInfo **info, int async, int *pending, uint32_t wait_ms,
                           VkPipelineUse **use) {
    if (use) *use = NULL;
    if (info) *info = NULL;''')
    text = replace(text, '''    VkPipeline pipe = p ? p->info.pipeline : VK_NULL_HANDLE;
    plat_mutex_unlock(&P.lock);
    if (wait) {''', '''    VkPipeline pipe = p ? p->info.pipeline : VK_NULL_HANDLE;
    graphics_fast_claim(p, pipe, use);
    plat_mutex_unlock(&P.lock);
    if (wait) {''')
    text = replace(text, 'return graphics(s, info, 0, NULL, 0);', 'return graphics(s, info, 0, NULL, 0, NULL);')
    text = replace(text, '''    return graphics(s, info, A.on, pending, wait_ms);
}''', '''    return graphics(s, info, A.on, pending, wait_ms, NULL);
}

VkPipeline vk_pipeline_graphics_acquire(const VkPipeState *s, const VkPipeInfo **info, int *pending, uint32_t wait_ms,
                                       VkPipelineUse **use) {
    return graphics(s, info, A.on, pending, wait_ms, use);
}

VkPipeline vk_pipeline_graphics_memo_acquire(const VkPipeInfo *info, VkPipelineUse **use) {
    *use = NULL;
    Pipe *p = (Pipe *)((char *)info - offsetof(Pipe, info));
    VkPipeline pipe = __atomic_load_n(&info->pipeline, __ATOMIC_ACQUIRE);
    // Optimized handles remain resident, so their steady-state memo hits need no mutex or lease.
    if (!pipe || pipe != __atomic_load_n(&p->fast_identity, __ATOMIC_ACQUIRE)) return pipe;
    plat_mutex_lock(&P.lock);
    pipe = info->pipeline;
    graphics_fast_claim(p, pipe, use);
    plat_mutex_unlock(&P.lock);
    return pipe;
}''')
    text = replace(text, '''    if (!use->compute_uses || use->compute_uses == UINT32_MAX)
        rt_fatal("vk_pipeline: invalid recording use");
    use->compute_uses++;''', '''    uint32_t *count = use->info.bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS ? &use->fast_uses : &use->compute_uses;
    if (!*count || *count == UINT32_MAX) rt_fatal("vk_pipeline: invalid recording use");
    ++*count;''')
    text = replace(text, '''        if (!use->compute_uses) rt_fatal("vk_pipeline: compute use released twice");
        idle = !--use->compute_uses && !use->compute_pinned;
        if (idle) idle_compute_push(use);''', '''        if (use->info.bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
            if (!use->fast_uses) rt_fatal("vk_pipeline: graphics use released twice");
            if (!--use->fast_uses) idle = graphics_fast_retire(use);
        } else {
            if (!use->compute_uses) rt_fatal("vk_pipeline: compute use released twice");
            idle = !--use->compute_uses && !use->compute_pinned;
            if (idle) idle_compute_push(use);
        }''')
    text = replace(text, '''"pipelines swapped in (%llu queued "''',
        '''"pipelines swapped in (%llu superseded handles retired, %llu queued "''')
    return replace(text, '''(unsigned long long)P.g.swaps, (unsigned long long)P.g.requeued,''',
        '''(unsigned long long)P.g.swaps, (unsigned long long)P.g.fast_retired, (unsigned long long)P.g.requeued,''')


def draw(text):
    text = (use_names(text).replace('compute_recording_use', 'pipeline_recording_use')
            .replace('ncompute', 'npipelines').replace('ccompute', 'cpipelines')
            .replace('r->compute', 'r->pipelines'))
    text = replace(text, '    VkPipelineUse **compute;', '    VkPipelineUse **pipelines;')
    text = replace(text, '''static void pipeline_recording_use(VkExec *ex, VkPipelineUse *use) {
    CbRes *r = cb_res(ex);''', '''static void pipeline_recording_use(VkExec *ex, VkPipelineUse *use) {
    if (!use) return;
    CbRes *r = cb_res(ex);''')
    text = replace(text, '''    VkPipeline p;
    const char *why = NULL;
    uint64_t w0''', '''    VkPipeline p;
    VkPipelineUse *fast_use __attribute__((cleanup(vk_pipeline_use_release))) = NULL;
    const char *why = NULL;
    uint64_t w0''')
    text = replace(text, '        p = __atomic_load_n(&info->pipeline, __ATOMIC_ACQUIRE);',
        '        p = vk_pipeline_graphics_memo_acquire(info, &fast_use);')
    head, tail = text.split('// ---- looking ahead', 1)
    head, changes = re.subn(r'vk_pipeline_graphics_async\(&s, &info, &pending, ([^;]+)\);',
                            r'vk_pipeline_graphics_acquire(&s, &info, &pending, \1, &fast_use);', head)
    assert changes == 5
    text = head + '// ---- looking ahead' + tail
    return replace(text, '    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_GRAPHICS, p);',
                   '    pipeline_recording_use(ex, fast_use);\n    bind_pipeline(ex, VK_PIPELINE_BIND_POINT_GRAPHICS, p);')


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    payloads = {}
    with ZipFile(archive) as bundle:
        for filename, transform in {'vk.h': header, 'vk_pipeline.c': pipeline, 'vk_exec_draw.c': draw}.items():
            name = 'runtime/' + filename
            raw = bundle.read(name)
            assert digest(raw) == effective[name]
            payloads[name] = transform(raw.decode()).encode()
    composition = {'parent_exe_sha256': PARENT_SHA, 'composer_sha256': digest(Path(__file__).read_bytes()),
                   'effective_lane_sha256': {name: digest(data) for name, data in payloads.items()}}
    lane = HERE / 'integrated-inputs' / digest(json.dumps(composition, sort_keys=True).encode())[:16]
    for name, raw in payloads.items():
        path = lane / 'lane' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.exists():
            assert path.read_bytes() == raw
        else:
            path.write_bytes(raw)
    write(lane / 'composition.json', composition)
    write(lane / 'lane.json', {'layout_changes': False, 'files': list(payloads)})
    recipe = (PARENT / 'build_candidate.py').read_text(encoding='utf8')
    settings = {'FAST_PARENT': f'OUT.parent / {PARENT.name!r}', 'FAST_SHA': repr(proof['sha256']),
                'FAST_INPUT': repr(proof['input_manifest_sha256']), 'FAST_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-4849956c"\n',
        ''.join(f'{name} = {value}\n' for name, value in settings.items()) + 'BASELINE = OUT / "baseline-972d3ee1"\n')
    for old, new in [('with ZipFile(CUSTODY_PARENT /', 'with ZipFile(FAST_PARENT /'),
                     ('check_runnable(CUSTODY_PARENT, CUSTODY_SHA)', 'check_runnable(FAST_PARENT, FAST_SHA)'),
                     ('"exe_sha256": CUSTODY_SHA, "inputs"', '"exe_sha256": FAST_SHA, "inputs"'),
                     ('"parent_exe_sha256": CUSTODY_SHA,', '"parent_exe_sha256": FAST_SHA,'),
                     ('"parent": CUSTODY_SHA,', '"parent": FAST_SHA,'),
                     ('baseline {CUSTODY_SHA[:8]}', 'baseline {FAST_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_exec_xfer.c', 'vk_memory.c', 'vk_texture.c'}", "NATIVE_UNITS = {'vk_exec_draw.c', 'vk_pipeline.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n', '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, FAST_PARENT,
        FAST_SHA, FAST_INPUT, FAST_ARCHIVE, CUSTODY_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
