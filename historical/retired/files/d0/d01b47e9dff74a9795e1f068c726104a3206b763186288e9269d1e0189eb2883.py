"""Route measured texture pressure through shared resource admission at the submit boundary."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-graphics-fast-retirement'
PARENT_SHA = 'bf4f355f513b4caf6321a8e683c6e6e58578b132bdb35894007f01ff58f80f8d'
helpers = runpy.run_path(str(PARENT / 'compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))


def texture(text):
    start = text.index('// Commit and VRAM pressure share a byte target.')
    end = text.index('// ---------------------------------------------------------------- per-frame texture work', start)
    old = text[start:end]
    sample_start = old.index('    if (vram_pressure < 0)')
    sample_end = old.index('    // Raw providers consume host commit')
    sample = old[sample_start:sample_end].replace('if (submit_epoch & 7) return;', 'if (submit_epoch & 7) return (TexturePressure){0};')
    eligibility_start = old.index('    uint64_t pressure_need =')
    eligibility_end = old.index('    reclaim_stats.ns += kern_now_ns() - started;', eligibility_start)
    eligibility = old[eligibility_start:eligibility_end].replace('    if (want) {', '    uint64_t freed = 0;\n    if (want) {')
    eligibility = eligibility.replace('        uint64_t freed = content_reclaim(want, 0);', '        freed = content_reclaim(want, 0);')
    new = '''// Only the replay submit boundary can detach compatibility textures. Shared budget service orders
// this provider with other giveback; actual destruction still belongs to the established owners.
typedef struct {
    uint64_t over, commit, used, budget;
} TexturePressure;

static _Thread_local const TexturePressure *texture_pressure_cut;
static int commit_evict_on = -1;

static uint64_t reclaim_texture_pressure(uint64_t over, uint64_t commit_need, uint64_t cap_need,
                                         uint64_t used, uint64_t budget) {
''' + eligibility + '''    return freed;
}

static unsigned texture_budget_reclaim(void *unused, const RcAdmissionVector *deficit) {
    (void)unused;
    const TexturePressure *cut = texture_pressure_cut;
    if (!cut || !vk_ctx() || vk_device_is_lost()) return RC_BUDGET_RECLAIM_NONE;
    if (!plat_rmutex_trylock(&tex_lock)) return RC_BUDGET_RECLAIM_BUSY;
    if (tex_lock.depth != 1) {
        plat_rmutex_unlock(&tex_lock);
        return RC_BUDGET_RECLAIM_BUSY;
    }
    const uint64_t started = kern_now_ns();
    uint64_t gpu = 0;
    for (uint32_t d = RC_BUDGET_GPU_FIRST; d < RC_ADMISSION_MAX_DOMAINS; ++d)
        if (deficit->amount[d] > gpu) gpu = deficit->amount[d];
    uint64_t commit = deficit->amount[RC_BUDGET_COMMIT];
    if (commit > cut->commit) commit = cut->commit;
    if (gpu > cut->over) gpu = cut->over;
    unsigned result = RC_BUDGET_RECLAIM_NONE;
    if (commit && content_drop_providers_pressure(commit, gpu != 0)) {
        result |= RC_BUDGET_RECLAIM_DESTROYED;
        if (!commit_is_low() || commit_drops_held()) commit = 0;
        else if (commit_deficit < commit) commit = commit_deficit;
    }
    if (reclaim_texture_pressure(gpu, commit, 0, cut->used, cut->budget))
        result |= RC_BUDGET_RECLAIM_PENDING;
    reclaim_stats.ns += kern_now_ns() - started;
    plat_rmutex_unlock(&tex_lock);
    return result;
}

static void texture_budget_register(void *unused) {
    (void)unused;
    const uint32_t device = ((1u << RC_BUDGET_GPU_HEAPS) - 1u) << RC_BUDGET_GPU_FIRST;
    if (resource_core_budget_register_reclaimer(RC_BUDGET_TEXTURE, device | (1u << RC_BUDGET_COMMIT),
                                                texture_budget_reclaim, NULL) != RC_ADMISSION_OK)
        rt_fatal("vk: could not register shared texture pressure reclamation");
}

static TexturePressure texture_pressure_sample(void) {
''' + sample + '''    const uint64_t commit_need = low && !commit_drops_held() ? commit_deficit : 0;
    if (rel_head) drop_overwritten();
    const uint64_t cap = released_cap_bytes();
    const uint64_t retained = rel_bytes + material_ledger.retained_bytes;
    if (retained > cap) reclaim_texture_pressure(0, 0, retained - cap, used, budget);
    reclaim_stats.ns += kern_now_ns() - started;
    return (TexturePressure){over, commit_need, used, budget};
}

static uint64_t texture_pressure_peak(uint64_t available, uint64_t shortage) {
    return shortage <= UINT64_MAX - available ? available + shortage : UINT64_MAX;
}

static void texture_pressure_service(const TexturePressure *cut) {
    if (!cut->over && !cut->commit) return;
    VkCtx *c = vk_ctx();
    if (!c) return;
    RcBudgetSnapshot observed;
    resource_core_budget_snapshot(&observed);
    RcAdmissionVector peak = {{0}};
    if (cut->commit && (observed.sample.known_mask & (1u << RC_BUDGET_COMMIT)))
        peak.amount[RC_BUDGET_COMMIT] = texture_pressure_peak(observed.available.amount[RC_BUDGET_COMMIT], cut->commit);
    // The texture policy measures device-local pressure in aggregate. Send the request to the fullest
    // observed local heap; the budget still treats unrelated heaps and pending releases independently.
    unsigned selected = RC_ADMISSION_MAX_DOMAINS;
    long double fullest = -1;
    if (cut->over) for (unsigned heap = 0; heap < c->mem_props.memoryHeapCount && heap < RC_BUDGET_GPU_HEAPS; ++heap) {
        const unsigned d = RC_BUDGET_GPU_FIRST + heap;
        const uint64_t total = observed.sample.total.amount[d];
        if (!(c->mem_props.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ||
            !(observed.sample.known_mask & (1u << d)) || !total) continue;
        const long double fraction = (long double)observed.sample.free.amount[d] / total;
        if (selected == RC_ADMISSION_MAX_DOMAINS || fraction < fullest) selected = d, fullest = fraction;
    }
    if (selected != RC_ADMISSION_MAX_DOMAINS)
        peak.amount[selected] = texture_pressure_peak(observed.available.amount[selected], cut->over);
    if (!peak.amount[RC_BUDGET_COMMIT] && selected == RC_ADMISSION_MAX_DOMAINS) return;
    RcBudgetProgress progress;
    texture_pressure_cut = cut;
    resource_core_budget_service(1, &peak, &progress);
    texture_pressure_cut = NULL;
    if (rt_knob("TEXTURE_PRESSURE_TRACE", "0")) {
        static unsigned reports;
        if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 12)
            rt_log("resource-core texture pressure domain=%u gpu=%llu commit=%llu result=%#x remaining=%#x",
                   selected, (unsigned long long)cut->over, (unsigned long long)cut->commit,
                   progress.reclaim, progress.blocked_mask);
    }
}

'''
    text = text[:start] + new + text[end:]
    text = replace(text, 'void vk_texture_new_submit(void) {\n    lock();', '''void vk_texture_new_submit(void) {
    static PlatOnce pressure_once = PLAT_ONCE_INIT;
    plat_once(&pressure_once, texture_budget_register, NULL);
    lock();''')
    text = replace(text, '    sweep_pressure();', '    const TexturePressure pressure = texture_pressure_sample();')
    start = text.index('void vk_texture_new_submit(void) {')
    stop = text.index('\n}\n', start)
    assert text[start:stop].endswith('    unlock();')
    return text[:stop] + '\n    texture_pressure_service(&pressure);' + text[stop:]


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    name = 'runtime/vk_texture.c'
    with ZipFile(archive) as bundle:
        raw = bundle.read(name)
    assert digest(raw) == read(manifest)['effective_source_inputs'][name]
    raw = texture(raw.decode()).encode()
    composition = {'parent_exe_sha256': PARENT_SHA, 'composer_sha256': digest(Path(__file__).read_bytes()),
                   'effective_lane_sha256': {name: digest(raw)}}
    lane = HERE / 'integrated-inputs' / digest(json.dumps(composition, sort_keys=True).encode())[:16]
    path = lane / 'lane' / name
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        assert path.read_bytes() == raw
    else:
        path.write_bytes(raw)
    write(lane / 'composition.json', composition)
    write(lane / 'lane.json', {'layout_changes': False, 'files': [name]})
    recipe = (PARENT / 'build_candidate.py').read_text(encoding='utf8')
    settings = {'PRESSURE_PARENT': f'OUT.parent / {PARENT.name!r}', 'PRESSURE_SHA': repr(proof['sha256']),
                'PRESSURE_INPUT': repr(proof['input_manifest_sha256']), 'PRESSURE_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-972d3ee1"\n',
        ''.join(f'{key} = {value}\n' for key, value in settings.items()) + 'BASELINE = OUT / "baseline-bf4f355f"\n')
    for old, new in [('with ZipFile(FAST_PARENT /', 'with ZipFile(PRESSURE_PARENT /'),
                     ('check_runnable(FAST_PARENT, FAST_SHA)', 'check_runnable(PRESSURE_PARENT, PRESSURE_SHA)'),
                     ('"exe_sha256": FAST_SHA, "inputs"', '"exe_sha256": PRESSURE_SHA, "inputs"'),
                     ('"parent_exe_sha256": FAST_SHA,', '"parent_exe_sha256": PRESSURE_SHA,'),
                     ('"parent": FAST_SHA,', '"parent": PRESSURE_SHA,'),
                     ('baseline {FAST_SHA[:8]}', 'baseline {PRESSURE_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_exec_draw.c', 'vk_pipeline.c'}", "NATIVE_UNITS = {'vk_texture.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n', '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PRESSURE_PARENT,
        PRESSURE_SHA, PRESSURE_INPUT, PRESSURE_ARCHIVE, FAST_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
