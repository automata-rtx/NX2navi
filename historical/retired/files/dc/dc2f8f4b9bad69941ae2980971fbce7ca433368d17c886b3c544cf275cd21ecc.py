"""Pin the report-lifecycle and cadence repair on the verified direct-sampled parent."""

from hashlib import sha256
import json
from pathlib import Path
import runpy
import shutil


HERE = Path(__file__).resolve().parent
PARENT = HERE.with_name('resource-core-hybrid-direct-sampled-on-volume')
STAGE = HERE.with_name('resource-core-hybrid-area-part-progress')
REFERENCE = HERE.with_name('resource-core-hybrid-area-result-progress')


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def read(path):
    return json.loads(path.read_text(encoding='utf8'))


def write(path, data):
    path.write_text(json.dumps(data, indent=2) + '\n', encoding='utf8')


def compose():
    parent = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    assert parent['sha256'].startswith('8d5af794') and digest(manifest) == parent['input_manifest_sha256']
    assert digest(PARENT / 'source-overlay.zip') == parent['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    source = PARENT / 'inputs/runtime'
    staged = HERE / 'compose-on-8d5a'
    lifecycle = staged / 'lifecycle'
    cadence = staged / 'cadence'
    original_files = ('memory.c', 'resource_command_effects.c', 'resource_command_effects.h',
                      'vk.h', 'vk_exec.c', 'vk_exec_draw.c', 'vk_exec_xfer.c', 'vk_sync.c', 'vk_texture_uses.h')
    for name in original_files:
        assert digest(source / name) == effective[f'runtime/{name}'], name
    progress = runpy.run_path(str(STAGE / 'compose_result_progress.py'))['compose']
    xfer = runpy.run_path(str(STAGE / 'compose_result_xfer.py'))['xfer']
    progress(source, lifecycle, xfer)
    shutil.copyfile(source / 'vk_exec.c', lifecycle / 'runtime/vk_exec.c')
    runpy.run_path(str(STAGE / 'compose_result_cadence.py'))['compose'](lifecycle / 'runtime', cadence)

    files = {f'runtime/{name}': cadence / 'runtime' / name if (cadence / 'runtime' / name).is_file()
             else lifecycle / 'runtime' / name for name in original_files}
    pinned = {name: {'before': effective[name], 'after': digest(path)} for name, path in files.items()}
    basis = {'parent': parent['sha256'], 'parent_manifest': parent['input_manifest_sha256'],
             'parent_archive': parent['archive_sha256'], 'files': pinned}
    key = sha256(json.dumps(basis, sort_keys=True).encode()).hexdigest()[:16]
    out = HERE / 'integrated-inputs' / key
    for name, path in files.items():
        packaged = out / 'lane' / name
        packaged.parent.mkdir(parents=True, exist_ok=True)
        if packaged.exists():
            assert digest(packaged) == pinned[name]['after'], name
        else:
            shutil.copyfile(path, packaged)
    write(out / 'lane.json', {'layout_changes': False, 'files': sorted(pinned)})
    write(out / 'composition.json', {**basis, 'effective_lane_sha256': {n: p['after'] for n, p in pinned.items()}})

    recipe = (REFERENCE / 'build_candidate.py').read_text(encoding='utf8')
    for old, new in (
        ('def compile_units(hybrid, units, mapping, ordered_objects, env, syntax_only=False):',
         'def compile_units(hybrid, units, mapping, ordered_objects, env, syntax_only=False, jobs=2):'),
        ('ThreadPoolExecutor(max_workers=2)', 'ThreadPoolExecutor(max_workers=jobs)'),
        ("NATIVE_UNITS = {'memory.c', 'vk_exec_draw.c', 'vk_sync.c', 'vk_exec_xfer.c', 'resource_command_effects.c', 'vk_texture.c'}",
         "NATIVE_UNITS = {'memory.c', 'vk_exec.c', 'vk_exec_draw.c', 'vk_sync.c', 'vk_exec_xfer.c', 'resource_command_effects.c', 'vk_texture.c'}"),
    ):
        assert recipe.count(old) == 1, old
        recipe = recipe.replace(old, new)
    postlink = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))
    postlink['write_normal_builder'](HERE / 'build_candidate.py', recipe)
    print(out)


if __name__ == '__main__':
    compose()
