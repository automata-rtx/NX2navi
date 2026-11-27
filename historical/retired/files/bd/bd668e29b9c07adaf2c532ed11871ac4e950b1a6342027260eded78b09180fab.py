"""Repeat an exact protected named route with a 420-second wall allowance."""

from pathlib import Path
import sys
import types


def load(path, name, edits):
    source = path.read_text()
    for old, new in edits:
        if source.count(old) != 1:
            raise ValueError(f'Expected one protected wrapper anchor: {old}')
        source = source.replace(old, new)
    module = types.ModuleType(name)
    module.__file__ = str(path)
    sys.modules[name] = module
    exec(compile(source, str(path), 'exec'), module.__dict__)
    return module


def main(gameplay, candidate):
    original = gameplay / 'run_native_game_aa.py'
    sys.path[:0] = [str(gameplay), str(Path(__file__).resolve().parents[2] / 'tools/protected_harness')]
    from stage_gameplay import verify

    verify(original.read_text(encoding='utf8'))
    runner = load(original, 'run_native_game_aa', [('WALL_LIMIT = 275', 'WALL_LIMIT = 420')])
    entry = load(gameplay / 'launch_area.py', 'protected_named_route',
                 [('OUT / "area-launch.json"','OUT / "area-launch-natural.json"')])
    assert entry.runner is runner
    sys.argv = [str(gameplay / 'launch_area.py'), candidate]
    entry.main()


if __name__ == '__main__':
    main(Path(sys.argv[1]).resolve(strict=True), sys.argv[2])
