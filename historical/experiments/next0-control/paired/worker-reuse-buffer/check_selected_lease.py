"""Differential of the existing CPU binder with the fresh-lease selection guard."""

from pathlib import Path
import json
import os
from statistics import median
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent))
from apply_selected_lease import SOURCE, generate
from check_snapshot_index import part


def main():
    from build_pair import compile_one, wip_inputs

    sources = generate()
    detached = HERE / 'source/runtime'
    current = (detached / 'vk_usnap.c').read_text()
    validators = part(current, 'static const Reg *lease_region(', '\nuint64_t vk_usnap_capture(void)')
    begin = 'static void regular_submit_snapshot('
    end = '\nstatic void regular_retain_packed('
    original = part(SOURCE['vk_regular_buffer_draw.inc'].read_text(), begin, end).replace(
        'regular_submit_snapshot(', 'original_submit_snapshot(')
    candidate = part((detached / 'vk_regular_buffer_draw.inc').read_text(), begin, end)
    fixture = (HERE / 'selected_lease_fixture.c').read_text()
    fixture = fixture.replace('/* VALIDATORS */', validators).replace('/* BINDERS */', original + '\n' + candidate)
    work = HERE / 'lease-headless'
    work.mkdir(exist_ok=True)
    c, exe = work / 'fixture.c', work / 'selected-lease.exe'
    c.write_text(fixture, encoding='utf-8', newline='\n')
    root, _, _, overlay, _, _, commands, flags, _, _, _, _ = wip_inputs()
    clang = Path(flags[0])
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ['PATH'], TMP=str(work), TEMP=str(work))
    cmd = [str(clang), '-std=gnu17', '-O2', '-Wall', '-Wextra', '-Werror', str(c), '-o', str(exe)]
    subprocess.run([*cmd, '-fsanitize=undefined', '-fsanitize-trap=undefined'], env=env, check=True)
    subprocess.run([str(exe), '--check'], env=env, check=True)
    subprocess.run(cmd, env=env, check=True)
    measurements = subprocess.check_output([str(exe)], env=env, text=True).splitlines()
    tuples = [tuple(map(float, row.split())) for row in measurements]
    timings = dict(zip(('before', 'selected'), (median(column) for column in zip(*tuples, strict=True)), strict=True))
    for row in overlay['roots']:
        original_file = Path(row['name'])
        if original_file.parent.name == 'runtime' and original_file.name in sources:
            row['external-contents'] = (detached / original_file.name).as_posix()
    vfs = work / 'overlay.json'
    vfs.write_text(json.dumps(overlay), encoding='utf-8')
    for basename in ('vk_usnap.c', 'vk_exec_draw.c'):
        compile_one('runtime/' + basename, root, {}, commands.get(basename, flags), vfs, env, work)
    result = dict(sources=sources, production_units=['vk_usnap.c', 'vk_exec_draw.c'],
                  passed_sanitized_differential=True, validator_median_ns=timings, trials_ns=tuples)
    (HERE / 'selected-lease-receipt.json').write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
