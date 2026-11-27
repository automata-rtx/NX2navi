"""Prepare the same named transition on the exact result-lifecycle candidate."""

import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import sys


HERE = Path(__file__).resolve().parent
ORIGINAL = HERE.with_name('resource-core-hybrid-area-return-buffer-complete')
OUT = HERE.with_name('resource-core-hybrid-area-return-results')
sys.path.insert(0, str(HERE.parents[1] / 'tools/protected_harness'))
from stage_gameplay import prepare


def read(path):
    return json.loads(path.read_text())


def write(path, value):
    path.write_text(json.dumps(value, indent=2) + '\n')


def replace(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f'Expected one exact launch anchor: {before!r}')
    return source.replace(before, after, 1)


def stage(parent, out):
    if parent.parent != HERE.parent or out.parent != HERE.parent or out == parent or out.exists():
        raise ValueError('Use a verified stage and a fresh private sibling output')
    normal = read(parent / 'verified-build.json')
    archived = read(ORIGINAL / 'input-manifest.json')
    name = 'runtime/debug_tools.c'
    debug = (ORIGINAL / 'inputs' / name).read_bytes()
    digest = sha256(debug).hexdigest()
    assert digest == archived['lane_inputs'][name]
    source = (parent / 'build_candidate.py').read_text()
    previous = 'RESULT' if '\nRESULT_PARENT = ' in source else 'DIRECT'
    at = source.index('\n', source.index('DIRECT_ARCHIVE = '))
    source = source[:at] + f"\nAREA_PARENT = OUT.parent / '{parent.name}'\nAREA_SHA = '{normal['sha256']}'\nAREA_INPUT = '{normal['input_manifest_sha256']}'\nAREA_ARCHIVE = '{normal['archive_sha256']}'" + source[at:]
    source = re.sub(r'^NATIVE_UNITS = \{.*\}$', "NATIVE_UNITS = {'debug_tools.c'}", source, count=1, flags=re.M)
    source = replace(source, f'with ZipFile({previous}_PARENT / "source-overlay.zip")', 'with ZipFile(AREA_PARENT / "source-overlay.zip")')
    source = replace(source, '    control = previous["baseline_link_control"]', f'''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, AREA_PARENT,
        AREA_SHA, AREA_INPUT, AREA_ARCHIVE, {previous}_SHA)
    control = previous["baseline_link_control"]''')
    for before, after in [
        ('check_runnable(DIRECT_PARENT, DIRECT_SHA)', 'check_runnable(RESULT_PARENT, RESULT_SHA)'),
        ('{"exe_sha256": DIRECT_SHA, "inputs": expected}', '{"exe_sha256": RESULT_SHA, "inputs": expected}'),
        ('{"parent": DIRECT_SHA, "lane": lane,','{"parent": RESULT_SHA, "lane": lane,'),
        ('"parent_exe_sha256": DIRECT_SHA, "artifact_root":','"parent_exe_sha256": RESULT_SHA, "artifact_root":'),
        ('"parent_input_manifest_sha256": DIRECT_INPUT,','"parent_input_manifest_sha256": RESULT_INPUT,'),
        ('baseline {DIRECT_SHA[:8]}','baseline {RESULT_SHA[:8]}'),
    ]:
        source = replace(source, before.replace('DIRECT_', previous + '_'), after.replace('RESULT_', 'AREA_'))
    source = replace(source, '             "live_game_evidence": None, "exe"',
                     '             "diagnostic": "same-process area return",\n             "live_game_evidence": None, "exe"')
    source = replace(source, '"exe", "sha256", "artifact_root", "live_game_evidence")}',
                     '"exe", "sha256", "artifact_root", "live_game_evidence", "diagnostic")}')
    cleanup = source.index('    cleanup = OUT.parent')
    source = source[:cleanup] + source[source.index('\n\n\ndef main', cleanup):]
    (out / 'lane/runtime').mkdir(parents=True)
    (out / 'lane' / name).write_bytes(debug)
    write(out / 'lane.json', {'layout_changes': False, 'files': [name]})
    (out / 'build_candidate.py').write_text(source)
    output = out / 'gameplay'
    output.mkdir(exist_ok=True)
    for file in ('preflight.py', 'launch_pair.py', 'run_native_game_aa.py',
                 'terminal_report_native_aa.py', 'fg_companion.py', 'resource-path-game-stage.json', 'launch_area.py'):
        original = ORIGINAL / 'gameplay' / file
        if file == 'run_native_game_aa.py':
            (output / file).write_text(prepare(original.read_text(encoding='utf8')), encoding='utf8')
        elif file == 'preflight.py':
            text = replace(original.read_text(encoding='utf8'),
                           '    foreground = ctypes.windll.user32.GetForegroundWindow()\n'
                           '    require(foreground, "The default desktop has no foreground window")\n', '')
            (output / file).write_text(text, encoding='utf8')
        else:
            (output / file).write_bytes(original.read_bytes())
    plan = read(ORIGINAL / 'gameplay/area-plan.json')
    plan['renderer'] = {'leaf': parent.name, 'sha256': normal['sha256']}
    plan['settings'].update(FLIGHT_FRAMES='64', FLIGHT_EVERY='40')
    write(output / 'area-plan.json', plan)
    print(out)


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--parent', type=Path, default=HERE)
    cli.add_argument('--out', type=Path, default=OUT)
    args = cli.parse_args()
    stage(args.parent.resolve(strict=True), args.out.resolve())
