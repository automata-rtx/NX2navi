"""Prove on-demand relinks for approved inactive native drivers and preserve their exact link closure."""
from argparse import ArgumentParser
from hashlib import file_digest, sha256
import json
from pathlib import Path, PurePosixPath
import re
import stat
import subprocess
from zipfile import ZipFile

from checkpoint_capsule import BUILD, STORE, require, run_link

PROBES = {
    "buffer-image-transfer": ("focused-native/inputs-50ad4c9a2520", "focused-native/inputs-50ad4c9a2520-drawless"),
    "07": ("focused-converted/ee659198-astc", "focused-native/ee659198-content"),
    "08": ("focused-native/1b216c0d-pinned", "focused-native/ee659198-pinned"),
    "09": ("focused-native/driver",),
    "10c": ("focused-native/driver",),
    "11": ("focused-native/driver",),
    "11b": ("focused-native/driver",),
    "11c": ("focused-native/driver",),
    "11d": ("focused-native/driver", "rejected-70a0d912/focused-native"),
    "12": ("focused-native/driver-08ae-combined", "focused-native/driver-a6aaf771-cold-marks",
           "focused-native/driver-a6aaf771-cold-shared", "focused-native/driver-a6aaf771-cold-time",
           "focused-native/driver-a6aaf771", "focused-native/driver-bb4d5b32-v2"),
    "12b": ("focused-native-driver",),
    "12c": ("focused-native/driver-async-held", "focused-native/driver-exact"),
    "12e": ("driver-fee6-stress", "driver-fee6-reserved", "driver-fee6-discriminate"),
    "12f": ("driver-2dea-final",),
    "12g": ("driver-schedule",),
    "buffer-consumer": ("focused-native/driver-72c",),
    "budget": ("focused-native/a6aaf771-sample/driver",),
    "device-buffer": ("focused-native/a6aaf771-v2/driver",),
    "placed": ("focused-native/driver",),
    "native-physical-guards-on-transfer": ("focused-native/driver-d667-placed", "focused-native/driver-d667-placed-v2",
                                           "focused-native/driver-cd640-placed"),
    "present": ("syntax/9e96cbdce575-focused",),
    "transfer": ("focused-native/driver", "resolved-selection/focused-native/driver"),
}
OWNED = {f"resource-core-hybrid-{stage}/{path}": BUILD / f"resource-core-hybrid-{stage}" / path
         for stage, paths in PROBES.items() for path in paths}
PROOF = "on-demand-relink.json"


def sha(path, cache):
    info = path.stat()
    key = (path, info.st_size, info.st_mtime_ns, info.st_dev, info.st_ino)
    if key not in cache:
        with path.open("rb") as stream:
            cache[key] = file_digest(stream, "sha256").hexdigest()
    return cache[key]


def file_ok(path, boundary):
    require(path.is_relative_to(boundary) and path.resolve(strict=True) == path, f"Unowned native probe file: {path}")
    info = path.lstat()
    require(stat.S_ISREG(info.st_mode) and not (getattr(info, "st_file_attributes", 0) & 0x400),
            f"Nonregular or redirected native probe file: {path}")
    return path


def read(path):
    return json.loads(path.read_bytes())


def collect(root, cache):
    header = root / "verified-build.json"
    if not header.is_file():
        header = root / "verified-probe.json"
    proof = read(file_ok(header, root))
    expected = proof.get("sha256", proof.get("exe_sha256"))
    require(isinstance(expected, str) and re.fullmatch(r"[0-9a-f]{64}", expected), "No original native executable fingerprint")
    response = file_ok(root / "link.rsp", root)
    response_sha = sha(response, cache)
    require(response_sha == proof.get("link_response_sha256", proof.get("response_sha256", response_sha)),
            "Native probe link order changed")
    source_archive = root / "probe-sources.zip"
    source_pin = proof.get("source_archive_sha256", proof.get("archive_sha256"))
    if source_pin is not None:
        fingerprint = sha(file_ok(source_archive, root), cache)
        require(source_pin == fingerprint, "Native probe source archive changed")
        with ZipFile(source_archive) as archive:
            require(archive.testzip() is None, "Native archived source corrupt")
        source = {source_archive.name: fingerprint}
    else:
        source = {}
        for name, expected_source in proof["source_overlay"].items():
            require(re.fullmatch(r"runtime/[A-Za-z0-9_]+\.(?:c|h|inc)", name), "Unexpected legacy probe source")
            original = file_ok(root / "inputs" / PurePosixPath(name), root)
            require(sha(original, cache) == expected_source, "Legacy native probe source changed")
            source[original.relative_to(root).as_posix()] = expected_source
        require(bool(source), "Incomplete legacy source closure")
    linked_paths = []
    for argument in response.read_text(encoding="utf-8").splitlines():
        require(re.fullmatch(r'"[^"\r\n]+"', argument), "Unexpected native link response")
        path = Path(argument[1:-1])
        require(path.is_absolute() and path.is_file() and path.suffix == ".o", "Native probe ordered object unavailable")
        linked_paths.append(path)
    require(len(set(linked_paths)) == len(linked_paths) > 700, "Invalid native probe object list")
    objects = {str(path): sha(path, cache) for path in linked_paths}
    for key in ("changed_objects", "rebuilt_objects", "reused_objects"):
        for name, fingerprint in proof.get(key, {}).items():
            require(objects.get(name) == fingerprint, f"Original pinned native probe object changed: {name}")
    command = proof["link"]
    require(Path(command[0]).name == "clang++.exe" and command.count("-Wl,--no-insert-timestamp") == 1 and
            command.count("-o") == 1 and [Path(arg[1:]) for arg in command if arg.startswith("@")] == [response],
            "Unverified deterministic native probe link arguments")
    tool = str(Path(command[0]))
    closure = {"exe_sha256": expected, "proof": {header.name: sha(header, cache)}, "response_sha256": response_sha,
               "source": source, "objects": objects, "tool": {tool: sha(Path(tool), cache)},
               "command_sha256": sha256(json.dumps(command).encode()).hexdigest()}
    return closure, command


def recreate(root, cache, restore=False):
    closure, command = collect(root, cache)
    expected = closure["exe_sha256"]
    certificate = root / PROOF
    origin = root / "ocarina.exe"
    if certificate.is_file():
        recorded = read(file_ok(certificate, root))
        require(all(recorded.get(k) == v for k, v in closure.items()), "A retained probe input changed after exact relink")
        if not restore:
            return closure, False
    if restore:
        require(not origin.exists() and certificate.is_file(), "Restore requires a certified retired probe")
    else:
        require(sha(file_ok(origin, root), cache) == expected, "Original native probe executable changed")
    name = root.relative_to(BUILD).as_posix()
    controls = STORE / "probe-relink-controls"
    controls.mkdir(exist_ok=True)
    require(controls.resolve(strict=True) == controls, "Unexpected probe control parent")
    temporary = controls / sha256(name.encode()).hexdigest()[:16]
    temporary.mkdir(exist_ok=True)
    require(temporary.resolve(strict=True) == temporary, "Unexpected native relink destination")
    exe = temporary / "ocarina.exe"
    link_map = temporary / "ocarina-reconstructed.map"
    require(not exe.exists() and not link_map.exists(), "Occupied native relink files")
    try:
        run_link(command, temporary, exe, link_map)
        require(sha(file_ok(exe, temporary), cache) == expected, f"Native probe did not reproduce {expected[:8]}")
        if restore:
            exe.rename(origin)
        else:
            closure = {**closure, "exact_relink": expected, "recovery": f'probe_capsule.py "{name}" --restore'}
            with certificate.open("x", encoding="utf-8") as archive:
                json.dump(closure, archive, indent=2)
                archive.write("\n")
    finally:
        for path in (exe, link_map):
            if path.is_file():
                file_ok(path, temporary).unlink()
    return closure, True


def rotate(remove, skipped, limit=None, after=None):
    cache = {}
    attempted = 0
    for relative, root in sorted(OWNED.items()):
        if after and relative <= after:
            continue
        exe = root / "ocarina.exe"
        if not exe.is_file():
            continue
        if not (root / PROOF).is_file():
            if limit is not None and attempted >= limit:
                break
            attempted += 1
        try:
            certificate, relinked = recreate(root, cache)
        except (ValueError, OSError, KeyError, subprocess.CalledProcessError) as error:
            skipped.append({"path": relative, "reason": str(error)})
            continue
        expected = certificate["exe_sha256"]
        if relinked:
            print("Verified exact inactive probe relink " + expected[:8], flush=True)
        require(sha(exe, cache) == expected, "Native probe changed before compaction")
        link_map = root / "ocarina.map"
        if link_map.is_file():
            remove(link_map, "native probe map regenerates from exact retained link closure", sha(link_map, cache))
        remove(exe, "inactive native probe reproduced exactly from preserved link closure", expected)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("probe", choices=sorted(OWNED))
    parser.add_argument("--restore", action="store_true")
    args = parser.parse_args()
    proof, relinked = recreate(OWNED[args.probe], {}, args.restore)
    print(json.dumps({"probe": args.probe, "exe_sha256": proof["exe_sha256"], "exact_relink": relinked}))
