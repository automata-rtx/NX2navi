from pathlib import Path
import hashlib
import json
import shutil

ROOT = Path("D:/NX2NaviPrivateDiagnostics/resource-path-cache")
BASELINE = Path(__file__).with_name("resource-core-hybrid-combined-on-cadence") / "gameplay/cache-seed-manifest.json"

def digest(path):
    if not path.is_file():
        return None
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()

def checked_folder(folder):
    folder.mkdir(parents=True, exist_ok=True)
    assert folder.resolve(strict=True) == folder and not folder.is_junction()
    return folder

def inventory(folder):
    files = {}
    for path in sorted(folder.rglob("*")):
        assert not path.is_symlink() and not path.is_junction() and path.resolve().is_relative_to(folder), path
        if path.is_file():
            files[path.relative_to(folder).as_posix()] = digest(path)
    return files

def adjusted(name, directory):
    path = directory / name
    assert path.resolve().is_relative_to(directory), path
    return path

def copy_verified(original, target, checksum):
    assert digest(original) == checksum, original
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(original, target)
    assert digest(target) == checksum, target

def prepare():
    record = json.loads(BASELINE.read_text())
    expected = record["shader_cache_seed_sha256"]
    key = hashlib.sha256(json.dumps(expected, sort_keys=True).encode()).hexdigest()
    root = checked_folder(ROOT / key)
    seed = checked_folder(root / "seed")
    work = checked_folder(root / "work")
    origin = (Path(record["source"]) / "shader-cache").resolve(strict=True)
    for name, sha in expected.items():
        target = adjusted(name, seed)
        if digest(target) != sha:
            copy_verified(adjusted(name, origin), target, sha)
    assert inventory(seed) == expected
    return seed, work, expected

def save_changes(work, expected, archive):
    actual = inventory(work)
    changed = {name: value for name, value in actual.items() if expected.get(name) != value}
    missing = sorted(expected.keys() - actual.keys())
    archive.mkdir(parents=True, exist_ok=True)
    if changed:
        payload = checked_folder(archive.resolve() / "files")
        for name, sha in changed.items():
            copy_verified(adjusted(name, work), adjusted(name, payload), sha)
    (archive / "change-manifest.json").write_text(json.dumps(dict(changed=changed, missing=missing), indent=2))
    return actual

def reset(seed, work, expected, preserved):
    actual = inventory(work)
    if any(expected.get(name) != sha for name, sha in actual.items()):
        actual = save_changes(work, expected, preserved)
    for name, sha in actual.items():
        if name not in expected:
            assert digest(adjusted(name, preserved.resolve() / "files")) == sha
            adjusted(name, work).unlink()
    for name, sha in expected.items():
        if actual.get(name) != sha:
            copy_verified(adjusted(name, seed), adjusted(name, work), sha)
    assert inventory(work) == expected
    return {"root": str(work), "seed": str(seed), "entries": len(expected)}
