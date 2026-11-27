"""Link the private reclaim fixture against the exact current production closure."""

from argparse import ArgumentParser
from pathlib import Path
import runpy
from zipfile import ZIP_DEFLATED, ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.with_name('resource-core-hybrid-area-result-cadence')
RECIPE = runpy.run_path(str(PARENT / 'build_candidate.py'))


def build(output, prewarm):
    units = ('vk_pipeline.c', 'gfx_shader.c', 'vk_exec_probe.c') if prewarm else (
        'resource_core_budget.c', 'vk_usnap.c', 'vk_texture.c', 'vk_exec_draw.c', 'vk_exec_probe.c')
    read, write, check = (RECIPE[key] for key in ('read_json', 'write_json', 'check_hash'))
    proof = read(PARENT / 'verified-build.json')
    check(PARENT / 'input-manifest.json', proof['input_manifest_sha256'])
    check(PARENT / 'source-overlay.zip', proof['archive_sha256'])
    check(PARENT / 'ocarina.exe', proof['sha256'])
    manifest = read(PARENT / 'input-manifest.json')
    check(PARENT / 'link.rsp', manifest['link_response_sha256'])
    order = RECIPE['read_response'](PARENT / 'link.rsp')
    known = {**manifest['baseline_link_inputs'], **manifest['recompiled_objects']}
    for group in ({str(obj): known[str(obj)] for obj in order}, manifest['generated_or_external_inputs'],
                  manifest['additional_link_inputs']):
        RECIPE['check_hashes'](group)

    sha = RECIPE['sha256']
    with ZipFile(PARENT / 'source-overlay.zip') as archive:
        files = {name: archive.read(name) for name in manifest['source_overlay']}
    for name, data in files.items():
        assert sha(data).hexdigest() == manifest['effective_source_inputs'][name]
    if prewarm:
        stage = HERE / 'prewarm-fixture'
        lane = read(stage / 'manifest.json')
        assert lane['parent'] == proof['sha256']
        fixture = lane['files']
    else:
        base = HERE / 'based-on-6b97'
        lane = read(base / 'composition-manifest.json')
        assert lane['parent_exe_sha256'] == proof['sha256']
        for name, hashes in lane['files'].items():
            assert hashes['parent'] == manifest['effective_source_inputs'][name]
            data = (base / name).read_bytes()
            assert sha(data).hexdigest() == hashes['candidate']
            files[name] = data
        stage = HERE / 'fixture'
        fixture = read(stage / 'manifest.json')
    for name, digest in fixture.items():
        data = (stage / 'runtime' / name).read_bytes()
        assert sha(data).hexdigest() == digest
        files['runtime/' + name] = data

    output.mkdir()
    roots = []
    for name, data in sorted(files.items()):
        path = output / 'inputs' / name
        RECIPE['materialize'](path, data)
        roots.append({'type': 'file', 'name': (RECIPE['SOURCE'] / name).as_posix(), 'external-contents': path.as_posix()})
    mapping = output / 'overlay.json'
    write(mapping, {'version': 0, 'case-sensitive': False, 'use-external-names': False, 'roots': roots})
    captured = read(RECIPE['HYBRID'] / 'input-manifest.json')
    RECIPE['stage_compile_templates'](captured, units, order)
    for name in units:
        args = captured['compile'][name]
        obj, = [item for item in order if item.name == f'rt_{Path(name).stem}.o']
        args[args.index('-o') + 1] = str(obj)
    RECIPE['compile_units'].__globals__['OUT'] = output
    env = RECIPE['link_environment'](captured)
    commands, replacements = RECIPE['compile_units'](captured, units, mapping, order, env, jobs=1)
    original_link = [arg for arg in manifest['link'] if arg not in ('-Wl,--trace', '-Wl,--no-insert-timestamp')]
    binary, command, _, response, libraries = RECIPE['link_candidate'](
        {**manifest, 'link': original_link}, order, replacements, env)
    assert libraries == manifest['additional_link_inputs']
    executable = output / 'ocarina.exe'
    binary.replace(executable)
    sources = output / 'probe-sources.zip'
    with ZipFile(sources, 'w', ZIP_DEFLATED, compresslevel=5) as archive:
        for name, data in sorted(files.items()):
            archive.writestr(name, data)
        branch_files = ('stage_prewarm.py', 'prewarm_probe.inc') if prewarm else ('stage_probe.py', 'native_probe.inc')
        for name in ('build_native.py', 'run_native.py', *branch_files):
            archive.write(HERE / name, name)
    digest = RECIPE['file_hash']
    write(output / 'verified-build.json', {'sha256': digest(executable), 'parent': proof['sha256'],
          'archive': digest(sources), 'response': digest(response), 'objects': {str(p): digest(p) for p in replacements.values()},
          'source': lane, 'fixture': fixture, 'compile': commands, 'link': command})
    print('Private required reclaim fixture', digest(executable), flush=True)


if __name__ == '__main__':
    cli = ArgumentParser(description=__doc__)
    cli.add_argument('output', type=Path)
    cli.add_argument('--prewarm', action='store_true')
    args = cli.parse_args()
    out = args.output.resolve()
    if out.parent != HERE or out.exists():
        cli.error('Use a fresh child directory in the private fixture leaf')
    build(out, args.prewarm)
