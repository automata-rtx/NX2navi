"""Exercise the pinned snapshot selector with and without the capture index."""

from pathlib import Path
import json
import os
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent))
from apply_snapshot_index import DIRECTORY, PINNED, generate


def part(source, begin, end):
    at = source.index(begin)
    return source[at:source.index(end, at)]


def main():
    from build_pair import compile_one, wip_inputs

    digest, target = generate()
    old_source, new_source = PINNED.read_text(), target.read_text()
    marker = 'static inline int usnap_find_lease('
    last = '\nint vk_usnap_find_lease('
    old = part(old_source, marker, last).replace('usnap_find_lease(', 'baseline_find(')
    new = part(new_source, marker, last).replace('usnap_find_lease(', 'candidate_find(')
    assert old.replace('baseline_find(', 'candidate_find(').replace(
        '(uint32_t)first_above(addr)', 'indexed_region(addr)') == new
    common = part(old_source, 'static int first_above(', 'static inline int usnap_find_lease(')
    # All production policy is retained. The fixture supplies Vulkan handle values, region
    # metadata, sampled clocks, the owner's publication point, and distinct worker cuts.
    fixture = (HERE / 'snapshot_index_fixture.c').read_text()
    fixture = fixture.replace('/* SELECTORS */', '\n'.join((common, DIRECTORY, old, new)))
    work = HERE / 'headless'
    work.mkdir(exist_ok=True)
    c = work / 'fixture.c'
    c.write_text(fixture, encoding='utf-8', newline='\n')
    exe = work / 'snapshot-index-fixture.exe'
    original, _, _, overlay, _, _, commands, flags, _, _, _, _ = wip_inputs()
    clang = Path(flags[0])
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ['PATH'], TMP=str(work), TEMP=str(work))
    base = [str(clang), '-O2', '-std=gnu17', '-Wall', '-Wextra', '-Werror', str(c), '-o', str(exe)]
    subprocess.run([*base, '-fsanitize=undefined', '-fsanitize-trap=undefined'], env=env, check=True)
    subprocess.run([str(exe), '--check'], env=env, check=True)
    subprocess.run(base, env=env, check=True)
    result = subprocess.check_output([str(exe)], env=env, text=True)
    print(result, end='')
    unit = 'runtime/vk_usnap.c'
    overlay['roots'] = [{**row, 'external-contents': target.as_posix()} if row['name'].endswith('/' + unit) else row
                        for row in overlay['roots']]
    vfs = work / 'overlay.json'
    vfs.write_text(json.dumps(overlay), encoding='utf-8')
    compile_one(unit, original, {}, commands.get(Path(unit).name, flags), vfs, env, work)
    (HERE / 'headless-receipt.json').write_text(json.dumps(dict(source_sha256=digest,
        production_translation_unit_compiled=True, sanitizer_differential_pass=True,
        fixture_timings=result.splitlines()), indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
