"""Link a small exact-parent derivative to exercise real compute pipeline residency."""

from argparse import ArgumentParser
from hashlib import sha256
import json
import os
from pathlib import Path


HERE = Path(__file__).resolve().parent
BASE = HERE.parents[1] / 'resource-core-hybrid-placed-opaque/focused-native/stage.py'
UNITS = {'vk_exec.c', 'vk_exec_probe.c', 'vk_pipeline.c'}
SHADER = HERE.parents[1] / 'resource-core-hybrid-native-copy-domain/plain-fixture/runtime/plain_writer_spv.h'


def replace(text, before, after):
    if text.count(before) != 1:
        raise ValueError(f'Expected one compute lifecycle seam: {before[:90]}')
    return text.replace(before, after, 1)


def fixture(out, original, payloads):
    del out
    pipeline = b'\n#include "focused_compute_residency.inc"\n'
    helpers = (HERE / 'residency.inc').read_bytes()
    payloads['runtime/vk_pipeline.c'] = original('vk_pipeline.c').encode() + pipeline
    payloads['runtime/focused_compute_residency.inc'] = helpers
    probe = original('vk_exec_probe.c')
    payloads['runtime/focused_residency_dispatch.inc'] = (HERE / 'dispatch.inc').read_bytes()
    shader = payloads['runtime/focused_residency_spv.h'] = SHADER.read_bytes()
    anchor = 'int probe_vkexec(void) {'
    probe = replace(probe, anchor, '#include "focused_residency_dispatch.inc"\n\n' + anchor)
    anchor = '    uint8_t *guest = (uint8_t *)(uintptr_t)heap;'
    probe = replace(probe, anchor, anchor + '''
    if (rt_knob("FOCUSED_COMPUTE_RESIDENCY", "0") == 1) {
        int bad = focused_residency_dispatch(b, guest);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }''')
    payloads['runtime/vk_exec_probe.c'] = probe.encode()
    executor = original('vk_exec.c')
    anchor = '    return ex->recorded - part_start;   // what the last part holds'
    executor = replace(executor, anchor, '''    extern void focused_compute_check_part(int);
    focused_compute_check_part(ex->recorded - part_start);
''' + anchor)
    payloads['runtime/vk_exec.c'] = executor.encode()
    return sha256(helpers).hexdigest(), {'ordinary_storage_writer': sha256(shader).hexdigest()}


def archive_roots(recipe, effective, payloads):
    virtual = recipe['SOURCE']
    archive = recipe['CENSUS'] / 'archived-input'
    for name, expected in effective.items():
        if name in payloads:
            continue
        exact = recipe['BASELINE'] / name
        if not exact.is_file():
            exact = archive / name
        recipe['check_hash'](exact, expected)
        yield {'type': 'file', 'name': (virtual / name).as_posix(), 'external-contents': exact.as_posix()}


def main():
    cli = ArgumentParser(description=__doc__)
    cli.add_argument('parent', type=Path)
    cli.add_argument('expected_sha256')
    cli.add_argument('--syntax', action='store_true')
    args = cli.parse_args()
    parent = args.parent.resolve(strict=True)
    verified = json.loads((parent / 'verified-build.json').read_bytes())
    assert parent == HERE.parent and verified['sha256'] == args.expected_sha256
    manifest_path = parent / 'input-manifest.json'
    manifest_bytes = manifest_path.read_bytes()
    assert sha256(manifest_bytes).hexdigest() == verified['input_manifest_sha256']
    compiled = json.loads(manifest_bytes)['compile']['vk_pipeline.c']
    os.environ['TEMP'] = str(Path(compiled[-1]).parents[4])
    source = HERE / ('pin-' + args.expected_sha256[:16])
    source.mkdir(exist_ok=True)
    out = HERE / ('driver-' + args.expected_sha256[:8])
    composition = {'parent_exe_sha256': args.expected_sha256, 'source_overlay_sha256': verified['archive_sha256'], 'files': {}}
    (source / 'composition-manifest.json').write_text(json.dumps(composition, indent=2) + '\n', encoding='utf-8')
    template = BASE.read_text(encoding='utf-8')
    template = replace(template, 'UNITS = set(CHECK["UNITS"]) | {"vk_exec_probe.c"}', 'UNITS = FOCUSED_UNITS')
    template = replace(template, 'assert out.parent == HERE', 'assert out.parent == TARGET')
    template = replace(template, 'fixture_parent, shaders = fixture(out, original, payloads)',
                       'fixture_parent, shaders = compute_fixture(out, original, payloads)')
    template = replace(template, '        path = recipe["SOURCE"] / key', '''        path = recipe["BASELINE"] / key
        if not path.is_file():
            path = recipe["CENSUS"] / "archived-input" / key''')
    template = replace(template, '    roots = []', '    roots = list(frozen_roots(recipe, manifest["effective_source_inputs"], payloads))')
    template = replace(template, '''        for name in ("stage.py", "shader.py", "placed.vert", "placed.frag", "attachment_transfer.inc"):
            bundle.write(HERE / name, "probe/" + name)''', '''        for name in ("stage.py", "run.py", "residency.inc", "dispatch.inc"):
            bundle.write(TARGET / name, "probe/" + name)''')
    context = {'__file__': str(BASE), '__name__': 'compute_residency_recipe', 'TARGET': HERE,
               'compute_fixture': fixture, 'frozen_roots': archive_roots, 'FOCUSED_UNITS': UNITS}
    exec(compile(template, str(BASE), 'exec'), context)
    context['CHECK']['PINS']['PARENTS'][parent.name.removeprefix('resource-core-hybrid-')] = args.expected_sha256
    context['build'](parent, source, out, args.syntax)


if __name__ == '__main__':
    main()
