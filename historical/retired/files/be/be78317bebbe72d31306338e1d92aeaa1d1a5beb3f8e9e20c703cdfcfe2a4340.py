"""Verify or reproduce a retired intermediate executable from its retained exact link."""

import argparse
from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import stat
import subprocess
from zipfile import ZipFile


STORE = Path(__file__).resolve().parent
BUILD = STORE.parent
# These objects are inherited by subsequent builds even after the executable is retired.
LEGACY_RECONSTRUCTIBLE = {"01", "01-feedback", "02", "03", "05", "06"}
ADVANCED_RECONSTRUCTIBLE = {
    "05-on-06", "07", "08", "09", "10-on-09", "10b", "10c", "11", "11b", "11c", "11d",
    "12", "12-on-11c", "12b", "12c", "12d", "12e", "12f", "transfer", "placed-on-budget", "finite-mirror-on-inline",
    "finite-mirror-on-frontier", "bound-buffer-packet",
    "native-physical-guards-on-transfer", "native-physical-guards-on-segments",
}
SUPERSEDED_NORMAL = {
    "12g", "scene-parts", "budget-on-device", "device-buffer-on-11d", "transfer-resolved", "placed-cut",
    "placed-opaque", "inline-on-12g", "finite-mirror-ordered", "finite-gpa-on-mirror", "finite-gpa-footprint",
    "canonical-frontier-on-inline", "bound-buffer-on-footprint", "converted-arrays", "buffer-image-on-array",
    "native-image-readback", "mesh-indirect-on-readback", "converted-segments-on-mesh", "area-result-cadence",
    "combined-on-cadence", "dispatch-write-envelope", "storage-write-selection", "effect-mapping-recheck",
    "native-storage-origin", "prewarm-ownership",
}
RECONSTRUCTIBLE = LEGACY_RECONSTRUCTIBLE | ADVANCED_RECONSTRUCTIBLE | SUPERSEDED_NORMAL
PROOF = "retired-executable.json"


def sha(path):
    with Path(path).open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def check(path, expected):
    if sha(path) != expected:
        raise ValueError(f"Reproducible input differs from its identity: {path}")


def read(path):
    return json.loads(Path(path).read_bytes())


def require(condition, problem):
    if not condition:
        raise ValueError(problem)


def check_runnable(root, expected):
    path = root / "ocarina.exe"
    if path.is_file():
        check(path, expected)
        return "runnable"
    certificate = read(root / PROOF)
    require(certificate["exe_sha256"] == expected and certificate["variant"] == root.name and
            certificate["link_control"]["exact_exe_sha256"], "Unexpected retired executable receipt")
    check(root / "input-manifest.json", certificate["input_manifest_sha256"])
    check(root / "source-overlay.zip", certificate["archive_sha256"])
    check(root / "link.rsp", certificate["link_response_sha256"])
    control_name = certificate.get("link_control_stage", "03")
    require(control_name in RECONSTRUCTIBLE, "Unknown retired executable link control")
    control = STORE / ("relink-" + control_name) / "verified-relink.json"
    check(control, certificate["link_control_receipt_sha256"])
    require(read(control) == certificate["link_control"], "Retired checkpoint exact-link control differs")
    return "retired"


def inventory(root, executable_required=False, cache=None):
    manifest_path = root / "input-manifest.json"
    source = root / "source-overlay.zip"
    response = root / "link.rsp"
    proof = read(root / "verified-build.json")
    check(manifest_path, proof["input_manifest_sha256"])
    check(source, proof["archive_sha256"])
    manifest = read(manifest_path)
    expected = proof["exe_sha256"]
    require(expected == manifest["sha256"], "Executable identity differs between receipts")
    if executable_required:
        check(root / "ocarina.exe", expected)
    check(response, manifest["link_response_sha256"])
    ordered = response.read_text(encoding="utf-8").splitlines()
    require(all(re.fullmatch(r'"[^"\r\n]+"', line) for line in ordered), "Unexpected linker object response")
    own = {Path(name): pin for name, pin in {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}.items()}
    listed = [Path(line[1:-1]) for line in ordered]
    require(len(set(listed)) == len(listed) and listed, "Unexpected linker object inventory")
    def check_input(path, expected):
        if cache is None:
            return check(path, expected)
        path = Path(path)
        before = path.stat()
        identity = (path, before.st_size, before.st_mtime_ns, before.st_ctime_ns, before.st_ino, before.st_dev)
        actual = cache.get(identity)
        if actual is None:
            actual = sha(path)
            after = path.stat()
            require((after.st_size, after.st_mtime_ns, after.st_ctime_ns, after.st_ino, after.st_dev) == identity[1:],
                    f"Reproducible input changed during verification: {path}")
            cache[identity] = actual
        require(actual == expected, f"Reproducible input differs from its identity: {path}")

    for path in listed:
        check_input(path, own[path])
    for category in ("additional_link_inputs", "generated_or_external_inputs", "toolchain"):
        for path, digest in manifest[category].items():
            check_input(path, digest)
    with ZipFile(source) as archive:
        require(archive.testzip() is None, "Source archive corrupted")
    command = manifest["link"]
    require(command.count("-Wl,--no-insert-timestamp") == 1 and
            len([item for item in command if item.startswith("@")]) == 1 and
            Path(next(item[1:] for item in command if item.startswith("@"))) == response,
            "Unverified deterministic linker arguments")
    return proof, manifest, len(listed)


def controlled_dir(stage):
    path = STORE / ("relink-" + stage)
    path.mkdir(exist_ok=True)
    info = path.lstat()
    require(path.resolve(strict=True) == path and not stat.S_ISLNK(info.st_mode) and
            not (getattr(info, "st_file_attributes", 0) & 0x400), "Unexpected reconstruction directory link")
    return path


def relink(stage, remove_control):
    root = BUILD / ("resource-core-hybrid-" + stage)
    proof, manifest, objects = inventory(root)
    destination = controlled_dir(stage)
    exe = destination / "ocarina.exe"
    map_file = destination / "ocarina-reconstructed.map"
    require(not exe.exists() and not map_file.exists(), "Occupied reconstruction paths")
    run_link(manifest["link"], destination, exe, map_file)
    check(exe, proof["exe_sha256"])
    result = {"variant": root.name, "exact_exe_sha256": proof["exe_sha256"], "objects": objects,
              "input_manifest_sha256": proof["input_manifest_sha256"], "link_response_sha256": manifest["link_response_sha256"]}
    (destination / "verified-relink.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    if remove_control:
        exe.unlink()
        map_file.unlink(missing_ok=True)
    print(f"Verified exact relink {proof['exe_sha256'][:8]} using {objects} ordered objects", flush=True)
    return result


def run_link(args, destination, exe, map_file):
    command = args.copy()
    command[command.index("-o") + 1] = str(exe)
    command = [f"-Wl,-Map,{map_file}" if item.startswith("-Wl,-Map,") else item for item in command]
    directory = Path(command[0]).parent
    env = dict(os.environ, PATH=str(directory) + os.pathsep + os.environ.get("PATH", ""))
    subprocess.run(command, cwd=destination, env=env, stdout=subprocess.DEVNULL, check=True)


def restore(stage):
    root = BUILD / ("resource-core-hybrid-" + stage)
    require(root.resolve(strict=True) == root, "Unexpected checkpoint restore path")
    exe = root / "ocarina.exe"
    require(not exe.exists() and (root / PROOF).is_file(), "Restore expects a retired checkpoint with an empty executable path")
    expected = read(root / PROOF)["exe_sha256"]
    check_runnable(root, expected)
    relink(stage, False)
    temporary = controlled_dir(stage) / "ocarina.exe"
    # On Windows rename fails when the destination exists, preserving a concurrently rebuilt checkpoint.
    temporary.rename(exe)
    check(exe, expected)
    (temporary.parent / "ocarina-reconstructed.map").unlink(missing_ok=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--relink", required=True, choices=sorted(RECONSTRUCTIBLE))
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--control", action="store_true", help="remove only the temporary executable and map after exact verification")
    mode.add_argument("--restore", action="store_true", help="recreate the exact executable at its retired stage path")
    args = parser.parse_args()
    if args.restore:
        restore(args.relink)
    else:
        relink(args.relink, args.control)
