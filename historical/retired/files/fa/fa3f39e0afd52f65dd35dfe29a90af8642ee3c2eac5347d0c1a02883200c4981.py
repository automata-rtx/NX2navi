"""Switch an existing private game stage back to its verified route inputs."""
import json
from pathlib import Path

from reusable_diagnostic_cache import copy_verified, digest


STAGE = Path("D:/NX2NaviPrivateDiagnostics/resource-path-game-stage")
INSTALL = Path("F:/Games/2X2Navi")


def regular(path, root):
    return (path.parent == root and path.resolve() == path and
            not path.is_symlink() and not path.is_junction() and (not path.exists() or path.is_file()))


def prepare_locked(definition, shader_cache, executable, checksum, evidence, prior_executable=None):
    """Call with the shared GPU lease held and no active game."""
    assert STAGE.is_dir() and STAGE.resolve(strict=True) == STAGE and not STAGE.is_junction()
    assert evidence.is_dir() and evidence.resolve(strict=True) == evidence and not evidence.is_junction()
    assert Path(definition["stage"]) == STAGE and Path(definition["source"]) == INSTALL
    assert digest(executable) == checksum
    for name, target in {**definition["asset_links"], "shader-cache": shader_cache}.items():
        path = STAGE / name
        assert path.parent == STAGE and path.is_junction()
        assert path.resolve(strict=True) == Path(target).resolve(strict=True)
    links = set(definition["asset_links"]) | {"shader-cache"}
    expected = definition["file_sha256"]
    for path in STAGE.iterdir():
        if path.name not in links:
            assert regular(path, STAGE), path
    for name, sha in expected.items():
        assert regular(STAGE / name, STAGE)
        assert regular(INSTALL / name, INSTALL) and digest(INSTALL / name) == sha
    changed, recoverable = {}, {}
    staged_executable = STAGE / "ocarina.exe"
    for path in STAGE.iterdir():
        if path.name in links:
            continue
        before = digest(path)
        wanted = checksum if path == staged_executable else expected.get(path.name)
        if before == wanted:
            continue
        if path == staged_executable and prior_executable is not None:
            assert digest(prior_executable) == before
            recoverable[path.name] = {"file": str(prior_executable), "sha256": before}
            continue
        stored = evidence / path.name
        assert regular(stored, evidence) and not stored.exists(), stored
        copy_verified(path, stored, before)
        changed[path.name] = before
        if wanted is None:
            assert digest(stored) == digest(path) == before
            path.unlink()
    for name, sha in expected.items():
        target = STAGE / name
        if digest(target) != sha:
            copy_verified(INSTALL / name, target, sha)
    if digest(staged_executable) != checksum:
        copy_verified(executable, staged_executable, checksum)
    assert set(path.name for path in STAGE.iterdir()) == links | set(expected) | {staged_executable.name}
    assert all(digest(STAGE / name) == sha for name, sha in expected.items())
    assert digest(staged_executable) == checksum
    (evidence / "restoration.json").write_text(json.dumps({
        "stage": str(STAGE), "archived_file_sha256": changed, "recoverable_files": recoverable,
        "verified_executable": str(executable), "verified_executable_sha256": checksum,
        "verified_baseline_files": len(expected),
    }, indent=2))
    return staged_executable
