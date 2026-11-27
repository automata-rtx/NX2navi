"""Give the shared budget authority over never-acquired prewarmed compute pipelines."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-native-storage-origin'
PARENT_SHA = 'b1571647708d072edf2889d90a8180a0d818f5d83ef27b7c4cabceb2076a3923'
helpers = runpy.run_path(str(PARENT / 'compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))


def pipeline(text):
    text = replace(text, '''typedef struct Pipe {
    struct Pipe *next;''', '''typedef struct Pipe {
    struct Pipe *next, *idle_next, **idle_link;''')
    text = replace(text, 'static Pipe *pipes[PIPE_BUCKETS];',
        '''static Pipe *pipes[PIPE_BUCKETS];
static Pipe *idle_compute;
static PlatMutex idle_compute_reclaim_lock = PLAT_MUTEX_INIT;
static void idle_compute_register(void *unused);''')
    text = replace(text, '''    P.device = c->device;
    VkPhysicalDevicePushDescriptorPropertiesKHR''', '''    P.device = c->device;
    static PlatOnce once = PLAT_ONCE_INIT;
    plat_once(&once, idle_compute_register, NULL);
    VkPhysicalDevicePushDescriptorPropertiesKHR''')
    text = replace(text, '''            rt_fatal("vk_pipeline: required preparation admission failed (%d)", (int)status);
        if (!logged''', '''            rt_fatal("vk_pipeline: required preparation admission failed (%d)", (int)status);
        int reclaimed = 0;
        if (status == RC_ADMISSION_REFUSED) {
            RcBudgetProgress progress;
            resource_core_budget_service_idle(&cost, &progress);
            reclaimed = (progress.reclaim & RC_BUDGET_RECLAIM_DESTROYED) != 0;
        }
        if (!logged''')
    text = replace(text, '''        // settle their reservations while this job waits; shutdown explicitly cancels the pending build.
        resource_core_budget_wait(16);''', '''        // settle their reservations while this job waits; shutdown explicitly cancels the pending build.
        if (!reclaimed) resource_core_budget_wait(16);''')
    text = replace(text, '''// ---- graphics pipelines

typedef struct {                       // normalized''', '''// Startup and background results stay optional until a caller can take the VkPipeline
// or its descriptor information. The hash and idle-list transitions share P.lock.
static void idle_compute_publish(Pipe *pipe, int demanded) {
    pipe->pre = 1;
    if (demanded) return;
    pipe->idle_next = idle_compute;
    pipe->idle_link = &idle_compute;
    if (idle_compute) idle_compute->idle_link = &pipe->idle_next;
    idle_compute = pipe;
}

static void idle_compute_adopt(Pipe *pipe) {
    if (!pipe->idle_link) return;
    *pipe->idle_link = pipe->idle_next;
    if (pipe->idle_next) pipe->idle_next->idle_link = pipe->idle_link;
    pipe->idle_link = NULL;
    pipe->idle_next = NULL;
}

static unsigned idle_compute_reclaim(void *unused, const RcAdmissionVector *deficit) {
    (void)unused;
    (void)deficit;
    if (!plat_mutex_trylock(&idle_compute_reclaim_lock)) return RC_BUDGET_RECLAIM_BUSY;
    if (!plat_mutex_trylock(&P.lock)) {
        plat_mutex_unlock(&idle_compute_reclaim_lock);
        return RC_BUDGET_RECLAIM_BUSY;
    }
    enum { RETIRE_LIMIT = 8 };
    Pipe *retired[RETIRE_LIMIT];
    unsigned count = 0;
    VkDevice device = P.device;
    if (P.ready && !__atomic_load_n(&pipe_budget_stopping, __ATOMIC_ACQUIRE)) {
        while (idle_compute && count < RETIRE_LIMIT) {
            Pipe *pipe = idle_compute;
            Pipe **slot = &pipes[pipe->hash % PIPE_BUCKETS];
            while (*slot && *slot != pipe) slot = &(*slot)->next;
            if (*slot != pipe || pipe->used || pipe->building || !pipe->info.pipeline)
                rt_fatal("vk_pipeline: invalid dormant compute pipeline");
            *slot = pipe->next;
            idle_compute_adopt(pipe);
            retired[count++] = pipe;
        }
    }
    plat_mutex_unlock(&P.lock);
    for (unsigned i = 0; i < count; ++i) {
        vkDestroyPipeline(device, retired[i]->info.pipeline, NULL);
        free(retired[i]->bindings);
        free(retired[i]);
    }
    plat_mutex_unlock(&idle_compute_reclaim_lock);
    // Driver residency is opaque. The budget resamples actual headroom after destruction.
    return count ? RC_BUDGET_RECLAIM_DESTROYED : RC_BUDGET_RECLAIM_NONE;
}

static void idle_compute_register(void *unused) {
    (void)unused;
    const uint32_t domains = ((UINT32_C(1) << RC_ADMISSION_MAX_DOMAINS) - 1) & ~(1u << RC_BUDGET_STAGING);
    if (resource_core_budget_register_idle_reclaimer(RC_BUDGET_PIPELINE, domains, idle_compute_reclaim, NULL)
            != RC_ADMISSION_OK)
        rt_fatal("vk_pipeline: cannot register dormant compute pipeline reclamation");
}

// ---- graphics pipelines

typedef struct {                       // normalized''')
    text = replace(text, '''    if (p && !p->used) {   // the first dispatch of this run: the boot of the next runs keeps this shader's pipeline
        p->used = 1;''', '''    if (p && !p->used) {
        // Descriptor information and handles may remain in recorded parts. Once exposed, the result
        // follows the existing device-idle lifetime and is never reclaimed by startup admission.
        idle_compute_adopt(p);
        p->used = 1;''')
    text = replace(text, '''        if (flight) cs_flight_remove(cs);
        BG.building = NULL;''', '''        const int demanded = flight && cs_flight_remove(cs);
        BG.building = NULL;''')
    text = replace(text, '''            e->pre = 1;
            P.stats.compute++;''', '''            idle_compute_publish(e, demanded);
            P.stats.compute++;''')
    text = replace(text, '''    if (flight && cs_flight_remove(cs)) keep = 1;   // a dispatch waits for it''',
        '''    const int demanded = flight && cs_flight_remove(cs);
    if (demanded) keep = 1;''')
    text = replace(text, '''        e->pre = 1, kept = 1;
        P.stats.compute++;''', '''        idle_compute_publish(e, demanded);
        kept = 1;
        P.stats.compute++;''')
    text = replace(text, '''    vk_pipeline_save();
    plat_mutex_lock(&P.lock);
    vk_device_wait_idle();''', '''    vk_pipeline_save();
    // A shared callback may already be destroying detached pipelines outside P.lock.
    plat_mutex_lock(&idle_compute_reclaim_lock);
    plat_mutex_lock(&P.lock);
    vk_device_wait_idle();
    idle_compute = NULL;''')
    text = replace(text, '''    plat_xchg32(&P.ready, 0);
    plat_mutex_unlock(&P.lock);
}''', '''    plat_xchg32(&P.ready, 0);
    plat_mutex_unlock(&P.lock);
    plat_mutex_unlock(&idle_compute_reclaim_lock);
}''')
    return replace(text, '''// evicted), layouts, stage libraries, the job queues and the pipeline-keys.bin set.''',
        '''// evicted once acquired), layouts, stage libraries, the job queues and the pipeline-keys.bin set.''')


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    name = 'runtime/vk_pipeline.c'
    with ZipFile(archive) as bundle:
        original = bundle.read(name)
    assert digest(original) == read(manifest)['effective_source_inputs'][name]
    payload = pipeline(original.decode()).encode()
    composition = {'parent_exe_sha256': PARENT_SHA, 'composer_sha256': digest(Path(__file__).read_bytes()),
                   'effective_lane_sha256': {name: digest(payload)}}
    token = digest(json.dumps(composition, sort_keys=True).encode())[:16]
    lane = HERE / 'integrated-inputs' / token
    path = lane / 'lane' / name
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        assert path.read_bytes() == payload
    else:
        path.write_bytes(payload)
    write(lane / 'composition.json', composition)
    write(lane / 'lane.json', {'layout_changes': False, 'files': [name]})

    recipe = (PARENT / 'build_candidate.py').read_text(encoding='utf8')
    settings = {'WARM_PARENT': f'OUT.parent / {PARENT.name!r}', 'WARM_SHA': repr(proof['sha256']),
                'WARM_INPUT': repr(proof['input_manifest_sha256']), 'WARM_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-e813611e"\n',
        ''.join(f'{key} = {value}\n' for key, value in settings.items()) + 'BASELINE = OUT / "baseline-b1571647"\n')
    for old, new in [('with ZipFile(ORIGIN_PARENT /', 'with ZipFile(WARM_PARENT /'),
                     ('check_runnable(ORIGIN_PARENT, ORIGIN_SHA)', 'check_runnable(WARM_PARENT, WARM_SHA)'),
                     ('"exe_sha256": ORIGIN_SHA, "inputs"', '"exe_sha256": WARM_SHA, "inputs"'),
                     ('"parent_exe_sha256": ORIGIN_SHA,', '"parent_exe_sha256": WARM_SHA,'),
                     ('"parent": ORIGIN_SHA,', '"parent": WARM_SHA,'),
                     ('baseline {ORIGIN_SHA[:8]}', 'baseline {WARM_SHA[:8]}'),
                     ("NATIVE_UNITS = {'resource_core_registry.c', 'vk_exec_draw.c', 'vk_memory.c', 'vk_texture.c'}",
                      "NATIVE_UNITS = {'vk_pipeline.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n',
        '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, WARM_PARENT,
        WARM_SHA, WARM_INPUT, WARM_ARCHIVE, ORIGIN_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
