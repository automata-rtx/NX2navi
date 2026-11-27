"""Compose the complete direct and indirect compute write envelope on 22325fd2."""

from hashlib import sha256
import json
from pathlib import Path
import re
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-combined-on-cadence'
STAGED = HERE.parent / 'resource-core-hybrid-native-copy-domain/plain-writers-on-2232'
PARENT_SHA = '22325fd235ac3e16d777f51c33f49d83dd17e8992ee57749b245cbe4ffc039b8'


def digest(data):
    return sha256(data).hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def write(path, data):
    path.write_bytes((json.dumps(data, indent=2) + '\n').encode())


def replace(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f'Expected one dispatch write envelope anchor: {old[:100]!r}')
    return text.replace(old, new, 1)


def draw(text):
    # Keep the existing transfer coverage and use the adopted envelope as the native authority.
    text = replace(text, '''        (resource_effects_is_opaque(d->commands) || d->gpa || d->opcode == OP_CLEAR_BUF ||
            d->opcode == OP_UPDATE_UB)) {''',
        '        (resource_effects_is_opaque(d->commands) || d->gpa || d->opcode == OP_CLEAR_BUF)) {')
    text = replace(text, 'physical_image_members, physical_scratch_members;', 'physical_image_members;')
    text = replace(text, '''            resource_effects_record_opaque_part(emitted_native.recording, d->possible_linear_writes);

            if (d->explicit_buffer.memory && emitted_native.emissions == 1)
                attach_explicit_buffer_scope(d, part);
            if (d->physical_writes && d->physical_writer_part == part)
                attach_reflected_writer_scope(d);
            if (d->opaque_gpa_only && d->gpa_recorded && d->gpa_binding_part == part) {''',
        '''            const int physical_recorded = d->physical_writes && d->physical_writer_part == part &&
                attach_reflected_writer_scope(d);
            if (!physical_recorded) {
                resource_effects_record_opaque_part(emitted_native.recording, d->possible_linear_writes);
                if (d->explicit_buffer.memory && emitted_native.emissions == 1)
                    attach_explicit_buffer_scope(d, part);
            }
            if (!physical_recorded && d->opaque_gpa_only && d->gpa_recorded && d->gpa_binding_part == part) {''')
    return text


def writer(text, original):
    # Keep existing trace sampling and record the actual part for the newly covered commands.
    start = text.index('static void physical_writer_trace(')
    end = text.index('static void physical_writer_dispatch_issued(', start)
    before = original.index('static void physical_writer_trace(')
    after = original.index('// A generated finite address table', before)
    trace = original[before:after].replace('d->gpa_binding_part', 'd->physical_writer_part')
    text = text[:start] + trace + '''// Use the selected descriptor carriers and their writeback paths. Indirect dispatch also writes
// the group counts to its private constants. A finite GPA table covers only its own stores.
''' + text[end:]
    text = replace(text, '    d->physical_scratch_members = scratch_write != NULL;\n', '')
    text = replace(text, 'static void attach_reflected_writer_scope(', 'static int attach_reflected_writer_scope(')
    return replace(text, '''    if (status == RC_REGISTRY_OK) d->physical_writes = NULL; // The exact opaque writer now owns it.
''', '''    if (status == RC_REGISTRY_OK) d->physical_writes = NULL; // The exact opaque writer now owns it.
    return status == RC_REGISTRY_OK;
''')


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    staged_manifest = STAGED / 'composition-manifest.json'
    staged = read(staged_manifest)
    assert staged['parent_exe_sha256'] == PARENT_SHA
    effective = read(manifest)['effective_source_inputs']
    payloads = {}
    with ZipFile(archive) as bundle:
        for name, hashes in staged['files'].items():
            original = bundle.read(name)
            candidate = (STAGED / name).read_bytes()
            assert digest(original) == hashes['parent'] == effective[name]
            assert digest(candidate) == hashes['candidate']
            text = candidate.decode()
            if name == 'runtime/vk_exec_draw.c':
                result = draw(text)
            elif name == 'runtime/vk_native_writer_set.inc':
                result = writer(text, original.decode())
            else:
                raise ValueError(f'Unexpected dispatch write envelope file {name}')
            payloads[name] = result.encode()
    composition = {'parent_exe_sha256': PARENT_SHA,
                   'staged_manifest_sha256': digest(staged_manifest.read_bytes()),
                   'composer_sha256': digest(Path(__file__).read_bytes()),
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
    settings = {'DISPATCH_PARENT': f'OUT.parent / {PARENT.name!r}', 'DISPATCH_SHA': repr(proof['sha256']),
                'DISPATCH_INPUT': repr(proof['input_manifest_sha256']),
                'DISPATCH_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-d2ce226d"\n',
        ''.join(f'{name} = {value}\n' for name, value in settings.items()) + 'BASELINE = OUT / "baseline-22325fd2"\n')
    recipe = replace(recipe, 'with ZipFile(RESULT_PARENT / "source-overlay.zip") as archive:',
        'with ZipFile(DISPATCH_PARENT / "source-overlay.zip") as archive:')
    recipe = replace(recipe, 'check_runnable(RESULT_PARENT, RESULT_SHA)', 'check_runnable(DISPATCH_PARENT, DISPATCH_SHA)')
    recipe = replace(recipe, '"exe_sha256": RESULT_SHA, "inputs": expected', '"exe_sha256": DISPATCH_SHA, "inputs": expected')
    recipe = replace(recipe, '"parent_exe_sha256": RESULT_SHA,', '"parent_exe_sha256": DISPATCH_SHA,')
    recipe = replace(recipe, '"parent": RESULT_SHA,', '"parent": DISPATCH_SHA,')
    recipe = replace(recipe, 'baseline {RESULT_SHA[:8]}', 'baseline {DISPATCH_SHA[:8]}')
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n',
        '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, DISPATCH_PARENT,
        DISPATCH_SHA, DISPATCH_INPUT, DISPATCH_ARCHIVE, RESULT_SHA)
    control = previous["baseline_link_control"]
''')
    recipe = re.sub(r'^NATIVE_UNITS = .*$', "NATIVE_UNITS = {'vk_exec_draw.c'}", recipe, flags=re.M, count=1)
    recipe = replace(recipe, 'NATIVE_PRIVATE = {\n', "NATIVE_PRIVATE = {\n    'runtime/vk_native_writer_set.inc',\n")
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
