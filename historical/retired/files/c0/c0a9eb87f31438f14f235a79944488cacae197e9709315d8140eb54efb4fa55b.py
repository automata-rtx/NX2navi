"""Check numeric probe results on the protected private desktop."""

from argparse import ArgumentParser
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
BASE = BUILD / 'resource-core-hybrid-placed-opaque/focused-native/run.py'
replace = runpy.run_path(str(HERE / 'stage.py'))['replace']


def verify(evidence):
    expected = 'focused compute residency: dormant=1 recording=2 retired=2 stable_metadata=1 exact_words=64'
    matches = [line for line in evidence if expected in line]
    if len(matches) != 1:
        raise ValueError('Expected one complete compute handle lifecycle and 64 matching storage words')
    return {'dormant': 1, 'owned_recording_parts': 2, 'retired_handles': 2, 'stable_metadata': True, 'exact_words': 64}


def main():
    cli = ArgumentParser(description=__doc__)
    cli.add_argument('driver', type=Path)
    args = cli.parse_args()
    source = BASE.read_text(encoding='utf-8')
    source = replace(source, '    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}',
                     '''    settings.update(FOCUSED_COMPUTE_RESIDENCY="1")
    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}''')
    source = replace(source, '''            result = subprocess.run([str(exe), "--profile", str(profile), "--probe-vkexec"], cwd=output, env=env,
                                    stdout=stream, stderr=subprocess.STDOUT, timeout=45)''',
                     '''            with protected_launch([str(exe), "--profile", str(profile), "--probe-vkexec"],
                                  cwd=output, env=env, stdout=stream) as result:
                result.wait(timeout=45)''')
    source = replace(source, '''        observed = verify_draw(evidence, mode) if mode in RENDERED_MODES else runpy.run_path(str(ORIGINAL))["verify"](evidence, rows, require, mode)''',
                     '        observed = verify_compute(evidence)')
    source = replace(source, '"settings": settings, "observed": observed,',
                     '"settings": settings, "isolated_desktop": result.test_desktop, "observed": observed,')
    desktop = runpy.run_path(str(BUILD.parent / 'tools/protected_harness/isolated_desktop.py'))
    context = {'__file__': str(BASE), '__name__': 'compute_residency_runner', 'protected_launch': desktop['launch'],
               'verify_compute': verify}
    exec(compile(source, str(BASE), 'exec'), context)
    context['run'].__globals__['HERE'] = HERE
    context['MODES']['compute-residency'] = '0'
    context['run'](args.driver.resolve(strict=True), 'compute-residency', 'lifecycle')


if __name__ == '__main__':
    main()
