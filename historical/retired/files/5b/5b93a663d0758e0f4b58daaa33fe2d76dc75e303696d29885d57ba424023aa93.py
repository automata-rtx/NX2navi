"""Verify and restore the private Streamline companion for a paired play run."""
from pathlib import Path
import json
import shutil
import zipfile

from reusable_diagnostic_cache import digest

ROOT = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/world-visual-and-fg-cases-20261119")


def frozen_sdk_sources(archive, names):
    source = Path(archive["archive"])
    assert digest(source) == archive["archive_sha256"]
    with zipfile.ZipFile(source) as final:
        if "inputs-before.json" in final.namelist():
            return json.loads(final.read("inputs-before.json"))["worktree_paths"]
        spec = json.loads(final.read("diagnostic.json"))
    chain = spec["chain"]
    if not chain:
        raise RuntimeError("SDK verification requires the verified frozen compile root")
    found = {}
    checkpoint_base = Path(__file__).resolve().parent.parent
    private_store = ROOT.parent
    prior_binary = prior_archive = None
    for mark in chain + [{"directory": Path(__file__).resolve().parent.name, "archive_sha256": archive["archive_sha256"],
                           "exe_sha256": archive["exe_sha256"]}]:
        name = mark["directory"]
        assert Path(name).name == name and (checkpoint_base / name).is_dir()
        zipped = private_store / name / "source-checkpoint.zip"
        assert digest(zipped) == mark["archive_sha256"]
        with zipfile.ZipFile(zipped) as checkpoint:
            layer = json.loads(checkpoint.read("verified-build.json"))
            assert layer["sha256"] == mark["exe_sha256"]
            if prior_binary is None:
                assert not layer["diagnostic_overlay"]
                frozen = json.loads(checkpoint.read("inputs-before.json"))["worktree_paths"]
                found.update({name: frozen[name] for name in names})
            else:
                assert layer["diagnostic_overlay"] and prior_binary == layer["base_executable_sha256"]
                assert prior_archive == layer["base_source_archive_sha256"]
                for name in names:
                    if name in layer["edits"]:
                        raise RuntimeError(f"SDK paired source was rebuilt by a diagnostic overlay: {name}")
        prior_binary, prior_archive = mark["exe_sha256"], mark["archive_sha256"]
    return found


def load_case(mode, scene, archive, route, uid):
    plan = ROOT / ("fg-" + mode) / "profile-settings.json"
    case = json.loads(plan.read_text())
    assert case["scene"] == scene and Path(case["route"]) == route
    assert digest(route) == case["route_sha256"]
    assert digest(Path(case["profile_seed"]) / "account.uid") == digest(uid)
    proof = Path(case["sdk_proof"])
    assert digest(proof) == case["sdk_proof_sha256"]
    paired = json.loads(proof.read_text())
    frozen = frozen_sdk_sources(archive, paired["source_pairs"])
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
