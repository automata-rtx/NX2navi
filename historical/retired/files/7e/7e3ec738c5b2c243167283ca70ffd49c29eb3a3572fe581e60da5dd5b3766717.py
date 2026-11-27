"""Build or verify the shared-core integration in a private, reproducible stage."""
from pathlib import Path
import argparse
import importlib.util
import json
import shutil
import sys

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parent.parent
OUT = HERE / 'next7-workflow'
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(PROJECT / 'tools'))

def print_summary(result):
    # Full evidence stays in the per-run JSON; keep routine terminal output bounded.
    selected = {k: v for k, v in result.items() if k in
                ('status', 'core_checks_passed', 'performance_accepted', 'failures',
                 'route_complete', 'record')}
    print(json.dumps(selected, indent=2), flush=True)

def load(name, file):
    spec = importlib.util.spec_from_file_location(name, HERE / file)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('command', choices=('build', 'diagnostic', 'stage', 'kokiri', 'field', 'analyze'))
    parser.add_argument('--scene', choices=('kokiri', 'field'), default='kokiri', help='Scene to inspect with analyze')
    parser.add_argument('--attempt', type=int, default=1)
    parser.add_argument('--effects', action='store_true', help='Capture exact bound shader inputs; diagnostic only')
    parser.add_argument('--visual', action='store_true', help='Bounded in-game framebuffer thumbnails, never desktop capture')
    args = parser.parse_args()
    OUT.mkdir(exist_ok=True)
    if args.command == 'analyze':
        from datetime import datetime
        analysis = load('next7_diagnostic', 'next7_diagnostic.py')
        folder = OUT / 'runs' / f'candidate-{args.attempt:02}-{args.scene}'
        identity_path = folder / 'diagnostic-identity.json'
        if identity_path.exists():
            identity = json.loads(identity_path.read_text())
        else:
            bundle = analysis.identity_bundle(OUT)
            started = json.loads((folder / 'run.json').read_text())['started']
            if datetime.fromisoformat(bundle[0]['manifest_mtime_utc']) > datetime.fromisoformat(started):
                raise ValueError('Current build manifest postdates this run; recover its actual identity before analysis')
            identity = analysis.archive_identity(folder, bundle,
                'Retrospective verification of the still-staged executable and pre-run manifest timestamp; '
                'no contemporaneous identity record.')
        print_summary(analysis.analyze(folder, identity))
        return
    builder = load('build', 'next-build.py')
    builder.ROOT, builder.PROJECT = OUT, PROJECT
    import subprocess
    builder.BASE = subprocess.check_output(['git', '-C', str(PROJECT / '.worktrees/resource-path'),
                                           'rev-parse', '3404fc6'], text=True).strip()
    if args.command == 'build':
        sys.argv = ['next-build.py', 'candidate', '--jobs', '4']
        builder.main()
    elif args.command == 'diagnostic':
        m = json.loads((OUT / 'candidate/manifest.json').read_text())
        repo = PROJECT / '.worktrees/resource-path'
        assert all(builder.digest(repo/p) == h for p,h in m['input_hashes'].items()), 'Stale production build'
        diagnostic = load('build_diagnostic', 'build_diagnostic.py')
        sys.argv = ['build_diagnostic.py', 'candidate']
        diagnostic.main()
    elif args.command == 'stage':
        stage = load('stage', 'stage.py'); stage.ROOT = OUT
        sys.argv = ['stage.py', 'candidate', '--diagnostic']; stage.main()
        # Keep the same source-path configuration as the prior resource candidate; the harness sets display/FG.
        reference = HERE / 'next5-workflow/candidate/diagnostic/stage/nx2navi.ini'
        assert reference.is_file(), 'Reviewed prior candidate configuration missing'
        dest = OUT / 'candidate/diagnostic/stage'
        shutil.copyfile(reference, dest/'nx2navi.ini')
        record = json.loads((dest/'stage.json').read_text())
        record.update(settings_reference=str(reference), settings_sha256=builder.digest(dest/'nx2navi.ini'))
        (dest/'stage.json').write_text(json.dumps(record, indent=2))
    else:
        run = load('run_scene', 'run_scene.py'); run.ROOT, run.PROJECT = OUT, PROJECT
        run.benchk.env_settings.update(TRACE='perf', MOUSE_TRACE='0', FLIGHT='0')
        assert args.attempt > 0
        if args.effects:
            capsules = OUT / 'effect-inputs' / f'attempt-{args.attempt:02}'
            capsules.mkdir(parents=True, exist_ok=False)
            run.benchk.env_settings['EFFECT_CAPTURE_DIR'] = str(capsules)
        if args.visual:
            visual = OUT / ('visual' if args.command == 'kokiri' else 'visual-field') / f'attempt-{args.attempt:02}'
            visual.mkdir(parents=True, exist_ok=False)
            run.benchk.env_settings.update(FLIGHT='1', FLIGHT_FRAMES='64', FLIGHT_THUMBS='1',
                FLIGHT_SPIKE_MS='0', FLIGHT_EVERY='0',
                FLIGHT_AT='2160,2220,2340' if args.command=='kokiri' else '2160,2700,3300', FLIGHT_DIR=str(visual))
        analysis = load('next7_diagnostic', 'next7_diagnostic.py')
        bundle = analysis.identity_bundle(OUT)
        folder = OUT / 'runs' / f'candidate-{args.attempt:02}-{args.command}'
        if folder.exists():
            raise FileExistsError(f'Attempt already exists: {folder}; use analyze to inspect it without launching')
        original_write = run.benchk.write_json
        def write_run(path, value):
            if path == folder / 'run.json':
                analysis.archive_identity(folder, bundle, 'Captured and executable hash verified before launch.')
            original_write(path, value)
        run.benchk.write_json = write_run
        error = None
        try:
            sys.argv = ['run_scene.py', 'candidate', args.command, str(args.attempt)]
            run.main()
        except Exception as caught:
            error = f'{type(caught).__name__}: {caught}'
        finally:
            run.benchk.write_json = original_write
        if not (folder / 'run.json').exists() or not (folder / 'game.log.gz').exists():
            raise RuntimeError(error or 'Diagnostic run did not leave its required evidence')
        identity = json.loads((folder / 'diagnostic-identity.json').read_text())
        result = analysis.analyze(folder, identity, error)
        print_summary(result)
        if not result['core_checks_passed']:
            raise SystemExit(2)

if __name__ == '__main__':
    main()
