
"""Audit and compact this resource-path thread's private build outputs."""

import argparse
from collections import defaultdict
from datetime import datetime, timezone
from hashlib import file_digest
import gzip
import json
import msvcrt
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys


HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from checkpoint_capsule import (ADVANCED_RECONSTRUCTIBLE, LEGACY_RECONSTRUCTIBLE, SUPERSEDED_NORMAL, PROOF,
                                check_runnable, inventory as link_inventory)
from probe_capsule import OWNED as KNOWN_PROBES, rotate as rotate_native_probes
BUILD = HERE.parent.resolve(strict=True)
REPO = BUILD.parent
STAGES = {"01", "01-feedback", "02", "03", "04", "05", "05-combined", "05-on-06", "06", "07", "08", "09", "10", "10-on-09", "10b", "10c", "11", "11b", "11c", "11d", "12", "12-on-11c", "12b", "12c", "12d", "12e", "12f", "12g", "device-buffer", "device-buffer-on-11d", "transfer", "transfer-resolved", "placed", "placed-opaque", "placed-cut", "placed-on-budget", "budget", "budget-on-device", "normal-fea", "present", "gpu", "scene-parts"}
STAGES.update({"inline-on-12g", "finite-on-12g", "finite-on-inline", "finite-mirror-on-12g", "finite-mirror-on-inline", "buffer-consumer",
               "canonical-frontier-on-12g", "canonical-frontier-on-inline", "frontier-cut", "finite-mirror-on-frontier", "finite-mirror-ordered",
               "finite-gpa", "finite-gpa-on-mirror", "finite-gpa-footprint", "native-copy-domain", "native-copy-domain-on-mirror",
               "buffer-image-transfer", "buffer-image-projection", "buffer-image-on-bound", "bound-buffer-packet", "bound-buffer-on-footprint",
               "converted-arrays", "converted-segments", "converted-segments-on-mesh", "buffer-image-on-array",
               "converted-resident-on-segments", "converted-resident-on-physical",
               "admission-residual-on-resident", "area-part-progress", "area-part-transfer-safe",
               "area-part-buffer-complete", "area-return", "area-raw-census", "area-result-progress", "area-result-cadence", "area-return-results",
               "volume-material-on-area", "ordinary-physical-writers-on-area", "ordinary-physical-writers-on-cadence",
               "required-texture-reclaim", "combined-on-cadence", "dispatch-write-envelope", "storage-write-selection",
               "effect-mapping-recheck", "native-storage-origin", "prewarm-ownership", "compute-part-residency",
               "d32-transfer-custody", "graphics-fast-retirement", "texture-pressure-service", "graphics-pipeline-residency",
               "shared-retained-cap", "d32-copy-pair", "d32-custody-fallback",
               "direct-sampled-on-volume", "named-admission-on-direct",
               "native-writer-set-on-physical", "native-writer-set-on-resident",
               "native-writer-set-on-residual",
               "native-image-readback", "mesh-indirect", "mesh-indirect-on-readback",
               "native-physical-guards", "native-physical-guards-partial", "native-physical-guards-on-transfer",
               "native-physical-guards-partial-on-transfer", "native-physical-guards-on-segments",
               "native-physical-guards-partial-on-segments", "native-physical-guards-on-segments-buffer-output",
               "native-effect-origin", "native-effect-origin-after-transfer", "native-effect-origin-after-segments"})
ROOTS = {name: BUILD / ("resource-core-hybrid-" + name) for name in STAGES}
REPARSE = getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0x400)
RETIRED = {
    "01": ["attempts"],
    "02": ["attempts", "focused-native/candidate", "focused-native/parent-control"],
    "03": ["focused-native/parent-control"],
    "04": ["scratch-7f880ea1", "focused-native/candidate", "focused-native/parent-control",
           "focused-native/parent-aligned", "focused-native/candidate-holds/run-serial"],
    "05": ["scratch-59368aac", "scratch-96487338", "focused-native/parent-control",
           "focused-native/scratch-59368aac", "focused-native/finite-retry-96487338",
           "focused-native/external-disposition-96487338", "focused-native/external-disposition-layout",
           "focused-native/fault-layout", "focused-native/bounded-probe-layout"],
    "gpu": ["focused-native/run-first", "focused-native/independent", "focused-native/objects"],
}


def sha(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def require(test, message):
    if not test:
        raise RuntimeError(message)


def ordinary(info):
    return not stat.S_ISLNK(info.st_mode) and not (getattr(info, "st_file_attributes", 0) & REPARSE)


def scope(path):
    path = Path(path)
    require(path.is_absolute() and path.is_relative_to(BUILD), f"Unexpected path: {path}")
    anchor = BUILD / path.relative_to(BUILD).parts[0]
    require(anchor in ROOTS.values(), f"Path is outside the owned stage allowlist: {path}")
    for current in (anchor, *reversed([ancestor for ancestor in path.parents if ancestor.is_relative_to(anchor) and ancestor != anchor]), path):
        require(ordinary(current.lstat()) and current.resolve(strict=True) == current, f"Unexpected reparse point: {current}")
    return path


def scan(path):
    try:
        info = path.lstat()
    except FileNotFoundError:
        return
    if not ordinary(info):
        return
    if stat.S_ISREG(info.st_mode):
        yield path, info
    elif stat.S_ISDIR(info.st_mode):
        with os.scandir(path) as entries:
            for entry in entries:
                yield from scan(Path(entry.path))


def totals():
    fields = {}
    unique = {}
    links = defaultdict(list)
    for name, root in sorted(ROOTS.items()):
        items = list(scan(root))
        fields[name] = {"files": len(items), "logical_bytes": sum(info.st_size for _, info in items)}
        for path, info in items:
            identity = info.st_dev, info.st_ino
            unique[identity] = info.st_size
            if info.st_nlink > 1:
                links[identity].append((str(path), info.st_size, info.st_nlink))
    return {"stages": fields, "logical_bytes": sum(v["logical_bytes"] for v in fields.values()),
            "in_scope_unique_file_bytes": sum(unique.values()), "hardlinked_paths": sum(map(len, links.values())),
            "hardlinked_shared_logical_bytes": sum(group[0][1] * (len(group) - 1) for group in links.values()),
            "hardlink_groups": list(links.values())}


def pins():
    selected = {"starting": BUILD / "compatibility-9e33-current-allocator",
                **{name: path for name, path in ROOTS.items() if name != "gpu"}}
    result = {}
    for name, root in sorted(selected.items()):
        receipt = root / "verified-build.json"
        if not receipt.is_file():
            continue
        proof = read(receipt)
        expected = {"ocarina.exe": proof.get("exe_sha256", proof.get("sha256")),
                    "source-overlay.zip": proof.get("archive_sha256"),
                    "input-manifest.json": proof.get("input_manifest_sha256")}
        result[name] = {}
        for file, checksum in expected.items():
            if checksum:
                if file == "ocarina.exe":
                    check_runnable(root, checksum)
                else:
                    require(sha(root / file) == checksum, f"Working checkpoint differs: {root / file}")
                result[name][file] = checksum
    return result


def scalar_values(value):
    if isinstance(value, dict):
        for item in value.values():
            yield from scalar_values(item)
    elif isinstance(value, list):
        for item in value:
            yield from scalar_values(item)
    elif isinstance(value, str):
        yield value


def retain_named_pictures(gameplay):
    result = set()
    for path in gameplay.glob("*.json"):
        for value in scalar_values(read(path)):
            if len(value) > 450 or not value.lower().endswith(".png"):
                continue
            target = Path(value)
            if target.is_absolute():
                if target.is_relative_to(gameplay):
                    result.add(target)
            elif not target.drive and ".." not in target.parts:
                result.add(gameplay / target)
    return result


def compact_routes(gameplay, reviewed, remove):
    retained = retain_named_pictures(gameplay)
    review_path = gameplay / "visual-review.json"
    evidence_path = gameplay / "route-evidence.json"
    if reviewed and not (review_path.is_file() and evidence_path.is_file()):
        return
    review = read(review_path) if reviewed else {}
    evidence = read(evidence_path) if reviewed else {}
    for receipt, _ in scan(gameplay):
        if receipt.name != "run.json" or receipt.parent.parent.name != "diagnostic-runs":
            continue
        record = read(receipt)
        if record.get("exit_code") != 0 or not record.get("world_loaded"):
            continue
        if reviewed:
            scene = record.get("scene")
            assessment = evidence.get(scene, {})
            if (not review.get(scene, {}).get("passed") or
                record.get("executable_sha256") != assessment.get("candidate_executable") or
                not assessment.get("checks") or not all(assessment["checks"].values())):
                continue
        pairs = set(record.get("paired_capture_ids", {}).values())
        captures = record.get("swapchain_capture_sha256", {})
        if not pairs or not pairs <= captures.keys():
            continue
        flight = receipt.parent / "swapchain-captures"
        keep = {}
        dropping = {}
        for relative, checksum in captures.items():
            child = Path(relative)
            require(not child.is_absolute() and not child.drive and len(child.parts) == 2 and
                    ".." not in child.parts and re.fullmatch(r"f[0-9]+\.png", child.name),
                    f"Unexpected shape in capture inventory: {relative}")
            picture = flight / child
            if not picture.exists():
                require(relative not in pairs and picture not in retained, f"Missing retained capture: {picture}")
                continue
            scope(picture)
            require(sha(picture) == checksum, f"Capture changed since its receipt: {picture}")
            if relative in pairs or picture in retained:
                keep[relative] = checksum
            else:
                dropping[picture] = checksum
        if dropping:
            for picture, checksum in dropping.items():
                remove(picture, "unpaired reviewed WSI thumbnail", checksum)
            summary = {"original_run_receipt_sha256": sha(receipt), "original_capture_count": len(captures),
                       "removed_unpaired": len(captures) - len(keep), "retained_capture_sha256": keep}
            (receipt.parent / "thread-capture-retention.json").write_text(json.dumps(summary, indent=2) + "\n")


def compact_failed_named_table(gameplay, remove):
    failed_path = gameplay / "failed-pre-world.json"
    if not failed_path.is_file():
        return
    failed = read(scope(failed_path))
    launch = failed["launch"]
    candidate = launch["candidate_executable_sha256"]
    if not launch["protected_state_unchanged"]:
        return
    if "first_unavailable" in failed:
        if failed["named_tables_in_world"]:
            return
        failures = failed["first_unavailable"]
    else:
        if failed.get("world_reached") is not False:
            return
        failures = {scene: dict(row, exit=row["exit_code"]) for scene, row in failed["routes"].items()}
    for receipt, _ in scan(gameplay / "diagnostic-runs"):
        if receipt.name != "run.json" or receipt.parent.parent.name != "diagnostic-runs":
            continue
        run = read(scope(receipt))
        scene = run.get("scene")
        cause = failures.get(scene)
        if not cause or run.get("executable_sha256") != candidate or run.get("world_loaded") or run.get("exit_code") != cause["exit"]:
            continue
        log = gameplay / Path(cause["log"])
        if log != receipt.parent / "game.log.gz":
            continue
        require(scope(log).is_file(), "Named-table failure proof lost the compressed original log")
        if cause.get("log_sha256"):
            require(sha(log) == cause["log_sha256"], "Named-table failure log changed after its receipt")
        captures = run["swapchain_capture_sha256"]
        retained = set(sorted(captures, key=lambda name: int(Path(name).stem[1:]))[-2:])
        for relative, checksum in captures.items():
            suffix = Path(relative)
            require(not suffix.is_absolute() and not suffix.drive and len(suffix.parts) == 2 and
                    ".." not in suffix.parts and re.fullmatch(r"f[0-9]+\.png", suffix.name),
                    f"Unexpected failed candidate capture shape: {relative}")
            file = receipt.parent / "swapchain-captures" / suffix
            if file.is_file():
                scope(file)
                require(sha(file) == checksum, f"Failed candidate capture changed: {file}")
                if relative not in retained:
                    remove(file, "Retired pre-world named-table failure thumbnails", checksum)
            else:
                require(relative not in retained, f"Missing terminal pre-world thumbnail: {file}")
        (receipt.parent / "thread-capture-retention.json").write_text(json.dumps({
            "candidate": candidate, "original_run_receipt_sha256": sha(receipt), "original_capture_count": len(captures),
            "terminal_capture_sha256": {name: captures[name] for name in sorted(retained)},
            "failure_log_sha256": sha(log),
        }, indent=2) + "\n", encoding="utf-8")


def compact_focused_native(root, remove):
    for name in ("focused-native", "focused-placement"):
        focused = root / name
        if not focused.is_dir() or not ordinary(focused.lstat()):
            continue
        for proof_path in sorted(focused.glob("*/verified-probe.json")):
            out = proof_path.parent
            if not ordinary(out.lstat()) or not ordinary(proof_path.lstat()):
                continue
            proof = read(scope(proof_path))
            digest = proof.get("exe_sha256")
            canonical = out / "ocarina.exe"
            if not digest or not canonical.is_file() or not ordinary(canonical.lstat()) or sha(scope(canonical)) != digest:
                continue
            for run in sorted(out.glob("run-*")):
                if not run.is_dir() or not ordinary(run.lstat()):
                    continue
                duplicate = run / canonical.name
                if not duplicate.is_file() or not ordinary(duplicate.lstat()):
                    continue
                cases = []
                for path in run.glob("*.json"):
                    if not ordinary(path.lstat()):
                        continue
                    receipt = read(scope(path))
                    if not (receipt.get("mode") == path.stem and receipt.get("executable") == digest and
                            receipt.get("parent") == proof.get("parent_exe_sha256") and receipt.get("log_sha256")):
                        continue
                    log = path.with_suffix(".log")
                    cases.append(receipt.get("passed") is True and receipt.get("exit_code") == 0 and
                                 log.is_file() and ordinary(log.lstat()) and sha(scope(log)) == receipt["log_sha256"])
                if cases and all(cases) and sha(scope(duplicate)) == digest:
                    remove(duplicate, "successful focused run retained logs and executable at fixture root", digest)


def compact_link_map(root, checksum, remove):
    link_map = root / "ocarina.map"
    if not checksum or not link_map.is_file() or sha(scope(link_map)) != checksum:
        return
    compressed = root / f"ocarina-{checksum[:12]}.map.gz"
    if not compressed.exists():
        with link_map.open("rb") as source, compressed.open("xb") as body:
            with gzip.GzipFile(filename="", fileobj=body, mode="wb", mtime=0) as output:
                shutil.copyfileobj(source, output)
    with gzip.open(scope(compressed), "rb") as source:
        require(file_digest(source, "sha256").hexdigest() == checksum, "Compact link map differs")
    remove(link_map, "verified compressed link map retained", checksum)


def compact_accepted_05_witnesses(remove):
    root = ROOTS["05-on-06"]
    current = read(scope(root / "verified-build.json"))
    digest = current["sha256"]
    require(digest.startswith("c4e5dff3"), "05 witness retirement has an unexpected working checkpoint")
    review = read(scope(root / "gameplay" / "visual-review.json"))
    require(review["candidate_executable_sha256"] == digest and review["protected_state_unchanged"] and
            all(review[name]["passed"] for name in ("field", "kokiri")), "Protected 05 review has not passed")

    astc = root / "focused-native" / "c4e5dff3-astc"
    placement = root / "focused-placement" / "c4e5dff3-placement"
    required = [(astc, [("run.json", "probe.log"), ("run-no-progress.json", "probe-no-progress.log")]),
                (placement, [(f"run-first/{name}.json", f"run-first/{name}.log")
                              for name in ("ordered", "clear", "cancel", "remap", "excluded", "live-window")])]
    for derivative, cases in required:
        proof = read(scope(derivative / "verified-probe.json"))
        exe = derivative / "ocarina.exe"
        if not exe.is_file():
            continue
        require(proof["parent_exe_sha256"] == digest and sha(scope(exe)) == proof["exe_sha256"],
                "Native fixture does not match the accepted checkpoint")
        for receipt_name, log_name in cases:
            receipt = read(scope(derivative / receipt_name))
            require(receipt["passed"] and receipt["executable"] == proof["exe_sha256"] and
                    receipt["parent"] == digest and sha(scope(derivative / log_name)) == receipt["log_sha256"],
                    f"Unconfirmed retained native evidence: {receipt_name}")
        compact_link_map(derivative, proof["link_map_sha256"], remove)
        remove(exe, "accepted fixture is reconstructible from retained source and exact native run evidence", proof["exe_sha256"])


def rotate_historical_checkpoints(remove, skipped, published_source, bulk=False):
    link_control = HERE / "relink-03" / "verified-relink.json"
    if not link_control.is_file():
        return
    control = read(link_control)
    require(control["exact_exe_sha256"] == "43bd0dc103ac89e84429e35c95ccc3fadf03adc6d446914e2bb0d6e1b6ad4dea" and
            control["objects"] == 735, "Missing exact reproducible linker control")
    advanced_path = HERE / "relink-10c" / "verified-relink.json"
    advanced = read(advanced_path) if advanced_path.is_file() else None
    if advanced:
        require(advanced["exact_exe_sha256"] == "9e96cbdce575446a304fa1e3d4387da771e3db7139b85b05d1476060bd96e291" and
                advanced["objects"] == 736, "Recent-checkpoint link control differs from its actual verified build")
    advanced_candidates = ADVANCED_RECONSTRUCTIBLE | (SUPERSEDED_NORMAL if bulk else set())
    candidates = LEGACY_RECONSTRUCTIBLE | (advanced_candidates if advanced else set())
    verified_inputs = {}
    for name in sorted(candidates):
        root = ROOTS[name]
        exe = root / "ocarina.exe"
        if not exe.is_file():
            continue
        if exe == published_source:
            skipped.append({"path": root.relative_to(BUILD).as_posix(), "reason": "current desktop build"})
            continue
        scope(exe)
        try:
            proof, manifest, count = link_inventory(root, executable_required=True, cache=verified_inputs)
        except (ValueError, KeyError, FileNotFoundError) as error:
            if name in LEGACY_RECONSTRUCTIBLE:
                raise
            skipped.append({"path": root.relative_to(BUILD).as_posix(), "reason": str(error)})
            continue
        control_name = "10c" if name in advanced_candidates else "03"
        verified_control = advanced_path if control_name == "10c" else link_control
        receipt = {"variant": root.name, "exe_sha256": proof["exe_sha256"],
                   "input_manifest_sha256": proof["input_manifest_sha256"], "archive_sha256": proof["archive_sha256"],
                   "link_response_sha256": manifest["link_response_sha256"], "objects": count,
                   "link_control_receipt_sha256": sha(verified_control), "link_control": read(verified_control),
                   "recovery": f"checkpoint_capsule.py --relink {name}"}
        if control_name != "03":
            receipt["link_control_stage"] = control_name
        certificate = root / PROOF
        if certificate.exists():
            require(read(scope(certificate)) == receipt, "Unexpected historical checkpoint retirement receipt")
        else:
            with certificate.open("x", encoding="utf-8") as value:
                json.dump(receipt, value, indent=2)
                value.write("\n")
        compact_link_map(root, manifest["link_map_sha256"], remove)
        remove(exe, "retired checkpoint preserved by exact source/object/link pins", proof["exe_sha256"])
        check_runnable(root, proof["exe_sha256"])

    # Completed local witnesses with independent source recipe/identities and retained evidence.
    witnesses = {
        "02": ("focused-native/restore-fix", "run.json"),
        "03": ("focused-native/candidate", "run.json"),
        "04": ("focused-native/candidate-holds", "run-serial/retire.json"),
        "05": ("focused-native/detached-retry", "run.json"),
        "06": ("focused-native/d0acfa13-placement", "run-first/live-window.json"),
    }
    for name, (relative, case) in witnesses.items():
        root = ROOTS[name] / relative
        exe = root / "ocarina.exe"
        if not exe.is_file():
            continue
        proof = read(scope(root / "verified-probe.json"))
        receipt = read(scope(root / case))
        digest = proof["exe_sha256"]
        require(receipt["passed"] and receipt["executable"] == digest and sha(scope(exe)) == digest,
                f"Unverified focused witness retirement: {root}")
        compact_link_map(root, proof["link_map_sha256"], remove)
        remove(exe, "superseded focused derivative retained via source and run receipts", digest)

    duplicate_root = ROOTS["05"] / "focused-recovery-e109ff72"
    duplicate = duplicate_root / "ocarina.exe"
    if duplicate.is_file():
        first = read(scope(ROOTS["05"] / PROOF))
        duplicate_proof = read(scope(duplicate_root / "verified-build.json"))
        require(duplicate_proof["exe_sha256"] == first["exe_sha256"] and sha(scope(duplicate)) == first["exe_sha256"],
                "Unexpected independent 05 executable duplicate")
        remove(duplicate, "duplicate of retained independent 05 checkpoint identity", first["exe_sha256"])


def rotate_superseded_regular_probes(remove):
    accepted = ROOTS["10c"] / "gameplay" / "route-evidence.json"
    current = ROOTS["10c"] / "focused-native" / "driver"
    if not accepted.is_file() or not (current / "verified-build.json").is_file():
        return
    worlds = read(scope(accepted))
    if set(worlds) != {"field", "kokiri"}:
        return
    newest = read(scope(current / "verified-build.json"))
    checks = ("snapshot", "direct", "c0", "sampler", "mirror")
    for mode in checks:
        receipt = read(scope(current / f"run-actual-mirrored-{mode}" / "run.json"))
        if not (receipt["passed"] and receipt["verified_driver"] == newest["sha256"] and
                receipt["verified_candidate"] == newest["pinned_candidate_sha256"]):
            return

    for stage, label in (("10-on-09", "corrected"), ("10b", "original-widen")):
        driver = ROOTS[stage] / "focused-native" / "driver"
        exe = driver / "ocarina.exe"
        record = driver / "retired-probe.json"
        # A later explicit rebuild may have an active consumer of its own.
        if not exe.is_file() or record.is_file():
            continue
        proof_path = driver / "verified-build.json"
        proof = read(scope(proof_path))
        require(sha(scope(exe)) == proof["sha256"] and
                sha(scope(driver / "probe-sources.zip")) == proof["source_archive_sha256"] and
                sha(scope(driver / "link.rsp")) == proof["link_response_sha256"],
                f"Unverified superseded regular-buffer probe: {driver}")
        receipts = {}
        for mode in checks[:-1]:
            case = driver / f"run-{label}-{mode}" / "run.json"
            witness = read(scope(case))
            require(witness["passed"] and witness["verified_driver"] == proof["sha256"] and
                    witness["verified_candidate"] == proof["pinned_candidate_sha256"] and
                    sha(scope(case.with_name("probe.log"))) == witness["log_sha256"],
                    f"Regular-buffer provenance changed for {case}")
            receipts[case.relative_to(driver).as_posix()] = sha(scope(case))
        map_path = driver / "ocarina.map"
        map_sha = sha(scope(map_path)) if map_path.is_file() else None
        if map_sha:
            compact_link_map(driver, map_sha, remove)
        with record.open("x", encoding="utf-8") as output:
            json.dump({"sha256": proof["sha256"], "source_archive_sha256": proof["source_archive_sha256"],
                       "verified_build_sha256": sha(scope(proof_path)), "cases": receipts, "map_sha256": map_sha,
                       "replaced_by": newest["sha256"], "rebuild": "../stage.py"}, output, indent=2)
            output.write("\n")
        remove(exe, "superseded regular-buffer probe with retained run/source/object receipts", proof["sha256"])


def rotate_sampler_attempts(remove):
    focused = ROOTS["08"] / "focused-native"
    trusted = focused / "1b216c0d-pinned" / "run-first" / "run.json"
    if not trusted.is_file():
        return
    accepted = read(scope(trusted))
    if not accepted["passed"] or not accepted["actual_issued_set2_binding16_cell3"]:
        return
    proof = read(scope(trusted.parents[1] / "verified-probe.json"))
    require(accepted["executable"] == proof["exe_sha256"] and sha(scope(trusted.with_name("probe.log"))) == accepted["log_sha256"],
            "Corrected native sampler witness did not verify")
    for name in ("ee659198-control", "ee659198-recorded-control", "1b216c0d-sampler"):
        attempt = focused / name
        exe = attempt / "ocarina.exe"
        if not exe.is_file():
            continue
        attempt_proof = read(scope(attempt / "verified-probe.json"))
        digest = attempt_proof["exe_sha256"]
        require(sha(scope(exe)) == digest, "Unverified obsolete sampler executable")
        compact_link_map(attempt, attempt_proof["link_map_sha256"], remove)
        remove(exe, "replaced by actual NVN command-proven sampler witness and control", digest)


def rotate_budget_probe_attempts(remove):
    focused = ROOTS["budget"] / "focused-native"
    final = focused / "a6aaf771-sample/driver"
    report = final / "run-budget-budget/run.json"
    if not report.is_file():
        return
    receipt = read(scope(report))
    proof = read(scope(final / "verified-build.json"))
    if not receipt["passed"] or receipt["exit_code"] != 0:
        return
    require(receipt["verified_driver"] == proof["sha256"] and sha(scope(final / "ocarina.exe")) == proof["sha256"],
            "Budget gate belongs to a different native driver")
    require(sha(scope(final / "probe-sources.zip")) == proof["source_archive_sha256"] and
            sha(scope(report.with_name("probe.log"))) == receipt["log_sha256"],
            "Budget gate source or native log did not verify")
    for name in ("a6aaf771", "a6aaf771-gpa", "a6aaf771-init"):
        attempt = focused / name / "driver"
        exe = attempt / "ocarina.exe"
        if not exe.is_file():
            continue
        failed = read(scope(attempt / "verified-build.json"))
        require(sha(scope(exe)) == failed["sha256"] and
                sha(scope(attempt / "probe-sources.zip")) == failed["source_archive_sha256"],
                "Obsolete budget diagnostic identity changed")
        remove(exe, "Superseded budget diagnostic executable with exact source and logs retained", failed["sha256"])


def git(*args):
    return subprocess.check_output(["git", *args], cwd=REPO, text=True).strip()


def rotate_empty_prewarm_probe(remove):
    candidate = ROOTS["prewarm-ownership"]
    check = candidate / "host-check.json"
    manifest = candidate / "input-manifest.json"
    if not check.is_file() or not manifest.is_file():
        return
    test = read(scope(check))
    linked = read(scope(manifest))
    if not test["passed"] or test["runtime_sha256"] != linked["effective_source_inputs"]["runtime/vk_pipeline.c"]:
        return
    legacy = ROOTS["required-texture-reclaim"] / "prewarm-6b97"
    exe = legacy / "ocarina.exe"
    if not exe.is_file():
        return
    old = read(scope(legacy / "verified-build.json"))
    failed = read(scope(legacy / "prewarm-run-2/run.json"))
    require(failed["exit_code"] == 1 and failed["driver"] == old["sha256"] == sha(scope(exe)) and
            any("issued=0" in row for row in failed["operations"]) and
            sha(scope(legacy / "prewarm-run-2/probe.log")) == failed["log_sha256"] and
            sha(scope(legacy / "probe-sources.zip")) == old["archive"] and
            sha(scope(legacy / "link.rsp")) == old["response"],
            "Obsolete prewarm probe no longer matches its preserved rebuild inputs and empty result")
    remove(exe, "Superseded empty prewarm probe with exact source and logs retained", old["sha256"])


def latest_player():
    project = Path(git("rev-parse", "--path-format=absolute", "--git-common-dir")).resolve(strict=True).parent
    support = project / "build" / "latest-player"
    shader_cache = Path("D:/NX2NaviPrivateDiagnostics/latest-player-shader-cache")
    require(all(not p.resolve().is_relative_to(BUILD) for p in (support, shader_cache)),
            "Player launcher inputs must stay outside the diagnostic cleanup roots")
    state = support / "latest.json"
    if not state.is_file():
        return None, None
    record = read(state)
    target = Path(record["target"])
    require(target.resolve(strict=True) == target and target.parent.parent == support / "versions" and
            target.name == "ocarina.exe" and sha(target) == record["exe_sha256"],
            "The published desktop executable failed its retained identity")
    source = Path(record["source_build"]) / "ocarina.exe"
    return source, {"target": str(target), "sha256": record["exe_sha256"]}


def cleanup(stages=(), retired=False, accepted_05=False, rotate=False, probe_relinks=None, probe_after=None):
    published_source, published = latest_player()
    before = totals()
    initial_pins = pins()
    initial_free = shutil.disk_usage(BUILD).free
    removed = []
    skipped = []
    duplicate_binaries = defaultdict(list)

    def remove(path, reason, digest=None):
        scope(path)
        require(path != published_source, f"Cleanup cannot remove the current desktop build: {path}")
        info = path.lstat()
        require(stat.S_ISREG(info.st_mode), f"Cleanup only removes files: {path}")
        if digest is None and path.suffix.lower() in {".exe", ".o"}:
            digest = sha(path)
        if path.suffix.lower() == ".exe":
            duplicate_binaries[digest].append((str(path), info.st_size, info.st_dev, info.st_ino))
        path.unlink()
        removed.append({"path": path.relative_to(BUILD).as_posix(), "logical_bytes": info.st_size,
                        "hardlinks": info.st_nlink, "sha256": digest, "reason": reason})

    if retired:
        for name, paths in RETIRED.items():
            for relative in paths:
                for file, _ in list(scan(ROOTS[name] / relative)):
                    if file.name.lower() in {"ocarina.exe", "ocarina.map", "link-trace.log",
                                             "pipeline-cache.bin", "pipeline-cache-play.bin", "pipeline-binaries.bin"} or (
                                                 file.suffix.lower() in {".o", ".d"} and "objects" in file.parts):
                        remove(file, "retired diagnostic binary payload")
        standalone = ROOTS["gpu"] / "focused-native"
        for name in ("ocarina.exe", "ocarina.map", "link-trace.log"):
            file = standalone / name
            if file.is_file():
                remove(file, "superseded standalone driver fixture")
        compact_routes(ROOTS["04"] / "gameplay", False, remove)
    for stage in dict.fromkeys(stages):
        root = ROOTS[stage]
        proof = root / "input-manifest.json"
        if proof.is_file():
            compact_link_map(root, read(scope(proof)).get("link_map_sha256"), remove)
        compact_focused_native(root, remove)
        if stage == "08":
            rotate_sampler_attempts(remove)
        gameplay = root / "gameplay"
        if gameplay.is_dir():
            if stage in {"12-on-11c", "12b", "12c", "12d"}:
                compact_failed_named_table(gameplay, remove)
            compact_routes(gameplay, True, remove)
    if accepted_05:
        compact_accepted_05_witnesses(remove)
    if rotate or stages:
        rotate_historical_checkpoints(remove, skipped, published_source, bulk="texture-pressure-service" in stages)
        rotate_superseded_regular_probes(remove)
        rotate_budget_probe_attempts(remove)
    if rotate or "prewarm-ownership" in stages:
        rotate_empty_prewarm_probe(remove)
    if rotate:
        rotate_native_probes(remove, skipped, probe_relinks, probe_after)
    final_free = shutil.disk_usage(BUILD).free
    final_pins = pins()
    # Another active stage may add a verified build during the audit, but every previously observed one must match.
    require(all(final_pins.get(name) == expected for name, expected in initial_pins.items()),
            "A retained build identity changed during cleanup")
    runnable = {name for name in final_pins if name == "starting" or (ROOTS[name] / "ocarina.exe").is_file()}
    after = totals()
    _, published_after = latest_player()
    duplicates = [group for group in duplicate_binaries.values() if len(group) > 1]
    receipt = {"before": before, "after": after, "removed": removed,
               "published_desktop_build_before": published, "published_desktop_build_after": published_after,
               "logical_bytes_removed": sum(file["logical_bytes"] for file in removed),
               "drive_free_before": initial_free, "drive_free_after": final_free,
               "observed_drive_free_delta": final_free - initial_free, "verified_retained": final_pins,
               "verified_runnable": sorted(runnable), "verified_retired_checkpoints": sorted(set(final_pins) - runnable),
               "duplicate_deleted_executable_groups": duplicates, "rotation_skipped": skipped,
               "duplicate_deleted_executable_bytes": sum(group[0][1] * (len(group) - 1) for group in duplicates),
               "git_head": git("rev-parse", "HEAD"), "commits_ahead_of_origin_next": int(git("rev-list", "--count", "origin/NEXT..HEAD"))}
    stamp = datetime.now(timezone.utc).strftime("%Y%m%d-%H%M%S-%f")
    report = HERE / f"cleanup-{stamp}.json"
    report.write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(f"Removed {len(removed)} files / {receipt['logical_bytes_removed']:,} logical bytes. "
          f"Drive free space changed by {receipt['observed_drive_free_delta']:,} bytes. "
          f"Verified {len(runnable)} runnable and {len(final_pins) - len(runnable)} retired checkpoint identities. {report.name}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--retired", action="store_true")
    parser.add_argument("--accepted-05", action="store_true", help="compact verified 05 native fixtures after protected acceptance")
    parser.add_argument("--stage-end", action="append", default=[], choices=sorted(STAGES))
    parser.add_argument("--rotate-retired", action="store_true")
    parser.add_argument("--probe-relinks", type=int, help="maximum historical native probe relinks in one audit")
    parser.add_argument("--probe-after", choices=sorted(KNOWN_PROBES), help="continue after a previously audited probe")
    args = parser.parse_args()
    if args.probe_relinks is not None and (not args.rotate_retired or args.probe_relinks < 1):
        parser.error("--probe-relinks needs --rotate-retired and a positive count")
    if args.probe_after and not args.rotate_retired:
        parser.error("--probe-after needs --rotate-retired")
    if args.retired or args.stage_end or args.accepted_05 or args.rotate_retired:
        lock_path = HERE / "compaction.lock"
        with lock_path.open("a+b") as lock:
            lock.seek(0)
            try:
                msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
            except OSError:
                print("Another verified audit owns the build output compaction lock.", flush=True)
            else:
                try:
                    cleanup(args.stage_end, args.retired, args.accepted_05, args.rotate_retired, args.probe_relinks, args.probe_after)
                finally:
                    lock.seek(0)
                    msvcrt.locking(lock.fileno(), msvcrt.LK_UNLCK, 1)
    else:
        inventory = totals()
        print(json.dumps({key: value for key, value in inventory.items() if key != "hardlink_groups"}, indent=2))

