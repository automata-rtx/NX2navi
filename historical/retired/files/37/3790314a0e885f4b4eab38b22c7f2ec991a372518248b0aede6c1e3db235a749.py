"""Verify and restore the private Streamline companion for a paired play run."""
from pathlib import Path
import json
import shutil
import zipfile

from reusable_diagnostic_cache import digest

ROOT = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/world-visual-and-fg-cases-20261119")


def load_case(mode, scene, archive, route, uid):
    plan = ROOT / ("fg-" + mode) / "profile-settings.json"
    case = json.loads(plan.read_text())
    assert case["scene"] == scene and Path(case["route"]) == route
    assert digest(route) == case["route_sha256"]
    assert digest(Path(case["profile_seed"]) / "account.uid") == digest(uid)
    proof = Path(case["sdk_proof"])
    assert digest(proof) == case["sdk_proof_sha256"]
    paired = json.loads(proof.read_text())
    with zipfile.ZipFile(archive["archive"]) as zip:
        frozen = json.loads(zip.read("inputs-before.json"))["worktree_paths"]
    for name, hashes in paired["source_pairs"].items():
        if frozen.get(name) != hashes["worktree_sha256"]:
            raise RuntimeError(f"Frozen executable inputs differ from the paired SDK source: {name}")
    files = {proof.parent / name: sha for name, sha in paired["verified_files"].items() if name.endswith(".dll")}
    assert files[proof.parent / "nx2navi_dlssg.dll"] == case["sdk_dll_sha256"]
    assert all(digest(path) == sha for path, sha in files.items())
    return case, files


def install_locked(files, stage, evidence, restore):
    evidence.mkdir()
    for source, checksum in files.items():
        target = stage / source.name
        assert target.is_file() and target.resolve(strict=True) == target and not target.is_junction()
        before = digest(target)
        if before == checksum:
            continue
        saved = evidence / target.name
        shutil.copy2(target, saved)
        assert digest(saved) == before
        restore[target] = (saved, before)
        _replace_verified(source, target, checksum)


def restore_locked(restore):
    for path, (backup, checksum) in restore.items():
        _replace_verified(backup, path, checksum)


def _replace_verified(source, target, checksum):
    assert digest(source) == checksum
    transfer = target.with_suffix(target.suffix + ".staging")
    assert not transfer.exists() and transfer.resolve() == transfer
    shutil.copy2(source, transfer)
    assert digest(transfer) == checksum
    transfer.replace(target)
    assert digest(target) == checksum
