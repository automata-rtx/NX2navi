"""Put the released-texture retained cap under shared reclaim scheduling."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-graphics-pipeline-residency'
PARENT_SHA = 'e502f73958050cd6183f82c25fbd8e477e0ee9853a2402ebfce1deb1c67d82b0'
helpers = runpy.run_path(str(PARENT / 'compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))


def header(text):
    anchor = 'void resource_core_budget_service_idle(const RcAdmissionVector *peak, RcBudgetProgress *out);'
    return replace(text, anchor, anchor + '''
// A retention cap asks only the owning cache to retire its surplus. Keep it ordered with capacity giveback,
// without treating a cache-local size limit or pending retirement as a physical system deficit.
typedef unsigned (*RcBudgetRetentionFn)(void *context, uint64_t surplus);
void resource_core_budget_service_retention(uint64_t retained, uint64_t limit,
    RcBudgetRetentionFn reclaim, void *context, RcBudgetProgress *out);''')


def budget(text):
    anchor = 'void resource_core_budget_progress(void) {'
    return replace(text, anchor, '''void resource_core_budget_service_retention(uint64_t retained, uint64_t limit,
    RcBudgetRetentionFn reclaim, void *context, RcBudgetProgress *out) {
    if (!out) return;
    *out = (RcBudgetProgress){0};
    if (!reclaim || retained <= limit) return;
    budget_lock();
    init_locked();
    if (B.servicing) {
        out->event = B.event;
        out->reclaim = RC_BUDGET_RECLAIM_BUSY;
        budget_unlock();
        return;
    }
    B.servicing = 1;
    budget_unlock();
    const unsigned result = reclaim(context, retained - limit);
    budget_lock();
    if (result & RC_BUDGET_RECLAIM_DESTROYED) sample_locked(2);
    B.servicing = 0;
    budget_changed();
    *out = (RcBudgetProgress){.event = B.event, .reclaim = result};
    budget_unlock();
}

''' + anchor)


def texture(text):
    text = replace(text, '    uint64_t over, commit, used, budget;',
                   '    uint64_t over, commit, used, budget, retained, limit;')
    text = replace(text, '''    const uint64_t cap = released_cap_bytes();
    const uint64_t retained = rel_bytes + material_ledger.retained_bytes;
    if (retained > cap) reclaim_texture_pressure(0, 0, retained - cap, used, budget);
    reclaim_stats.ns += kern_now_ns() - started;
    return (TexturePressure){over, commit_need, used, budget};''', '''    const uint64_t cap = released_cap_bytes();
    const uint64_t retained = rel_bytes + material_ledger.retained_bytes;
    reclaim_stats.ns += kern_now_ns() - started;
    return (TexturePressure){over, commit_need, used, budget, retained, cap};''')
    text = replace(text, 'static void texture_pressure_service(const TexturePressure *cut) {',
                   'static void texture_physical_pressure_service(const TexturePressure *cut) {')
    marker = '// ---------------------------------------------------------------- per-frame texture work'
    text = replace(text, marker, '''static unsigned texture_cap_reclaim(void *context, uint64_t surplus) {
    const TexturePressure *cut = context;
    if (!vk_ctx() || vk_device_is_lost()) return RC_BUDGET_RECLAIM_NONE;
    if (!plat_rmutex_trylock(&tex_lock)) return RC_BUDGET_RECLAIM_BUSY;
    if (tex_lock.depth != 1) {
        plat_rmutex_unlock(&tex_lock);
        return RC_BUDGET_RECLAIM_BUSY;
    }
    const uint64_t started = kern_now_ns();
    const uint64_t current = rel_bytes + material_ledger.retained_bytes;
    const uint64_t excess = current > cut->limit ? current - cut->limit : 0;
    const uint64_t request = excess < surplus ? excess : surplus;
    const uint64_t retired = request ? reclaim_texture_pressure(0, 0, request, cut->used, cut->budget) : 0;
    reclaim_stats.ns += kern_now_ns() - started;
    plat_rmutex_unlock(&tex_lock);
    return retired ? RC_BUDGET_RECLAIM_PENDING : RC_BUDGET_RECLAIM_NONE;
}

static void texture_pressure_service(TexturePressure *cut) {
    texture_physical_pressure_service(cut);
    RcBudgetProgress cap;
    resource_core_budget_service_retention(cut->retained, cut->limit, texture_cap_reclaim, cut, &cap);
    if (cap.reclaim & RC_BUDGET_RECLAIM_PENDING && rt_knob("TEXTURE_PRESSURE_TRACE", "0")) {
        static unsigned reports;
        if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 8)
            rt_log("resource-core texture retention retained=%llu limit=%llu pending=1",
                   (unsigned long long)cut->retained, (unsigned long long)cut->limit);
    }
}

''' + marker)
    return replace(text, '    const TexturePressure pressure = texture_pressure_sample();',
                   '    TexturePressure pressure = texture_pressure_sample();')


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    payloads = {}
    with ZipFile(archive) as bundle:
        for filename, transform in {'resource_core_budget.h': header, 'resource_core_budget.c': budget, 'vk_texture.c': texture}.items():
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
    settings = {'CAP_PARENT': f'OUT.parent / {PARENT.name!r}', 'CAP_SHA': repr(proof['sha256']),
                'CAP_INPUT': repr(proof['input_manifest_sha256']), 'CAP_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-f9bd08dd"\n',
        ''.join(f'{key} = {value}\n' for key, value in settings.items()) + 'BASELINE = OUT / "baseline-e502f739"\n')
    for old, new in [('with ZipFile(GRAPHICS_PARENT /', 'with ZipFile(CAP_PARENT /'),
                     ('check_runnable(GRAPHICS_PARENT, GRAPHICS_SHA)', 'check_runnable(CAP_PARENT, CAP_SHA)'),
                     ('"exe_sha256": GRAPHICS_SHA, "inputs"', '"exe_sha256": CAP_SHA, "inputs"'),
                     ('"parent_exe_sha256": GRAPHICS_SHA,', '"parent_exe_sha256": CAP_SHA,'),
                     ('"parent": GRAPHICS_SHA,', '"parent": CAP_SHA,'),
                     ('baseline {GRAPHICS_SHA[:8]}', 'baseline {CAP_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_exec_draw.c', 'vk_pipeline.c'}", "NATIVE_UNITS = {'resource_core_budget.c', 'vk_texture.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n', '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, CAP_PARENT,
        CAP_SHA, CAP_INPUT, CAP_ARCHIVE, GRAPHICS_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
