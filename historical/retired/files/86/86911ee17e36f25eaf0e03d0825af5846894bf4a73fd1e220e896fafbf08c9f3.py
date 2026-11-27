"""Correct the retained material identity check on the verified historical-table parent."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-historical-table'
PARENT_SHA = 'cec0c91e43f9dd3c9b710bdd62bcbad88e7c7004922768f2de285ffbb1dae492'
helpers = runpy.run_path(str(HERE.parent / 'resource-core-hybrid-d32-transfer-custody/compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))


def correct_sample(source):
    return replace(source,
        """        entry->material == held->material->use.instance && entry->material->ready &&
        entry->material->resident.image == image && source_binding_current(entry);""",
        """        entry->material && entry->material->ready && entry->material->resident.image == image &&
        entry->material->resident.instance == held->material->use.instance && source_binding_current(entry);""")


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    sample = 'runtime/texture_table_sample.inc'
    with ZipFile(archive) as bundle:
        raw = bundle.read(sample)
    assert digest(raw) == read(manifest)['effective_source_inputs'][sample]
    corrected = correct_sample(raw.decode()).encode()
    composition = {'parent_exe_sha256': PARENT_SHA, 'effective_lane_sha256': {sample: digest(corrected)}}
    lane = HERE / 'integrated-inputs' / digest(json.dumps(composition, sort_keys=True).encode())[:16]
    destination = lane / 'lane' / sample
    destination.parent.mkdir(parents=True, exist_ok=True)
    if destination.exists():
        assert destination.read_bytes() == corrected
    else:
        destination.write_bytes(corrected)
    write(lane / 'composition.json', composition)
    write(lane / 'lane.json', {'layout_changes': False, 'files': [sample]})
    recipe = (PARENT / 'build_candidate.py').read_text(encoding='utf8')
    settings = {'PROVEN_PARENT': f'OUT.parent / {PARENT.name!r}', 'PROVEN_SHA': repr(proof['sha256']),
                'PROVEN_INPUT': repr(proof['input_manifest_sha256']), 'PROVEN_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-8664e225"\n',
        ''.join(f'{key} = {value}\n' for key, value in settings.items()) + 'BASELINE = OUT / "baseline-cec0c91e"\n')
    for old, new in [('with ZipFile(HISTORY_PARENT /', 'with ZipFile(PROVEN_PARENT /'),
                     ('check_runnable(HISTORY_PARENT, HISTORY_SHA)', 'check_runnable(PROVEN_PARENT, PROVEN_SHA)'),
                     ('"exe_sha256": HISTORY_SHA, "inputs"', '"exe_sha256": PROVEN_SHA, "inputs"'),
                     ('"parent_exe_sha256": HISTORY_SHA,', '"parent_exe_sha256": PROVEN_SHA,'),
                     ('"parent": HISTORY_SHA,', '"parent": PROVEN_SHA,'),
                     ('baseline {HISTORY_SHA[:8]}', 'baseline {PROVEN_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_exec_draw.c', 'vk_texture.c'}", "NATIVE_UNITS = {'vk_texture.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n', '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PROVEN_PARENT,
        PROVEN_SHA, PROVEN_INPUT, PROVEN_ARCHIVE, HISTORY_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
