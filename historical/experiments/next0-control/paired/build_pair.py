"""Relink frozen NEXT0 and WIP27 objects with isolated diagnostic overlays."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import ctypes
import hashlib
import io
import json
import mmap
import os
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import tarfile
import tempfile


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
ROOT = MATCH.parents[1]
LEGACY = ROOT / "build/resource-path-validation"
NEXT0_COMMIT = "00be9eb412e99299a4ee6258791c433488227116"
PINS = {
    "next0": "e7d0435138f679566bf2ae462123fedf393f42faee376f77b475bc42d43efa89",
    "wip27": "7d0295a4a3ac897f03dec25c4daccf2f1680990ba65638b725656a6b57b4d324",
}
RECORDER = "runtime/paired_guest_probe.h"
OLD_LIBS = ("vulkan-1", "SDL3", "opus", "vpx", ":libdav1d.a", "zstd", ":libatomic.a", "bcrypt",
            "ws2_32", "imm32", "uuid", "ole32", "user32", "shell32", "gdi32", "advapi32", "winmm")


def need(condition, message):
    if not condition:
        raise RuntimeError(message)


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def pinned(path, wanted):
    actual = digest(path)
    need(actual == wanted, f"Unexpected hash for {path}: {actual}")


def save(path, obj):
    path.write_text(json.dumps(obj, indent=2) + "\n", encoding="utf-8")


def manifest(path, sha):
    pinned(path, sha)
    return json.loads(path.read_bytes())


def read_objects(response, count):
    paths = [Path(line.strip('"')) for line in response.read_text().splitlines()]
    need(len(paths) == len(set(paths)) == count, f"Unexpected object list in {response}")
    return paths


def mapped(paths, original):
    return [{"type": "file", "name": (original / name).as_posix(), "external-contents": src.as_posix()}
            for name, src in paths.items()]


def old_inputs(out):
    old = LEGACY / "candidate"
    base = old / "diagnostic"
    checkpoint = manifest(LEGACY / "next-workflow/checkpoint.json",
                          "3faf531d847af3bfc9212b16a92c03b73a6c1bd842bf95dc1dbb759a8d0bb9c0")
    receipt_sha = "9513b0c5e2ad3b306611dd3d2128a71d8f80c7b55c904d9547320db0afc16c70"
    receipt = manifest(base / "manifest.json", receipt_sha)
    expected = receipt["input_hashes"]
    need(checkpoint["commit"] == NEXT0_COMMIT and checkpoint["source_input_hashes"] == expected,
         "Unexpected NEXT0 source receipt")
    archives = out / "base-source"
    if not archives.is_dir():
        archive = subprocess.check_output(
            ["git", "archive", "--format=tar", NEXT0_COMMIT, "runtime", "tools/make_game.py",
             "tools/build_shaders.py", "VERSION"], cwd=ROOT)
        with tarfile.open(fileobj=io.BytesIO(archive)) as tree:
            tree.extractall(archives, filter="data")
    paths = {}
    for name, sha in expected.items():
        source = archives / name
        if name == "VERSION":
            candidates = [(receipt["version"] + end).encode() for end in ("\n", "\r\n")]
        else:
            data = source.read_bytes()
            normalized = data.replace(b"\r\n", b"\n")
            candidates = [data, normalized, normalized.replace(b"\n", b"\r\n")]
        for candidate in candidates:
            if hashlib.sha256(candidate).hexdigest() == sha:
                if source.read_bytes() != candidate:
                    source.write_bytes(candidate)
                break
        else:
            raise RuntimeError(f"Unable to recover archived NEXT0 input {name}")
        if name.startswith("runtime/"):
            paths[name] = source
    original = ROOT / ".worktrees/resource-path"
    response = base / "link.rsp"
    pinned(response, "bf0ab90390a199ff3c015ba65ab27edcf3051dc4b5c237495f1a413efaaf491e")
    objects = read_objects(response, 721)
    clang = Path(receipt["compiler"])
    toolchain = clang.parents[1]
    cxx = clang.with_name("clang++.exe")
    headers = ROOT / "build/save-thumbnail-test"
    prior_game = Path("F:/Games/2X2Navi")
    runtime = original / "runtime"
    include = [runtime, headers, headers / "ui", runtime / "third_party/imgui",
               prior_game / "build-cache/lift", prior_game / "build-cache/gen", toolchain / "include/vma"]
    compile_flags = [str(clang), "-MD", "-MF", "_", "-MT", "dependencies", "-ivfsoverlay", "_",
                     "-c", "-std=gnu11", "-O2", "-fno-strict-aliasing", "-w",
                     *("-I" + str(i) for i in include), "-o", "_", "_"]
    link_flags = [str(cxx), "-Wl,--stack,16777216", "-o", "_", "@_", "-L", str(toolchain / "lib"),
                  *("-l" + lib for lib in OLD_LIBS)]
    pinned(base / "ocarina.exe", PINS["next0"])
    for name, sha in receipt["generated_objects"].items():
        pinned(Path(name), sha)
    aliases = {}
    for basename, sha in receipt["overlay_sources"].items():
        name = "runtime/" + basename
        source = old / "diagnostic-source" / name
        pinned(source, sha)
        need(expected[name] == receipt["overlay_originals"][basename], "Wrong old diagnostic overlay")
        expected[name] = sha
        paths[name] = source
        aliases[name] = source
    overlay = {"version": 0, "use-external-names": False, "case-sensitive": False}
    return (original, paths, aliases, overlay, response, objects, {}, compile_flags, link_flags,
            base / "ocarina.exe", receipt_sha, expected)


def wip_inputs():
    base = MATCH / "resource-lookup"
    receipt_sha = "c32f46f8af06c61ce8c26c9f49e340cb3220651eaa7f9639731c3d84170f6b97"
    parent = manifest(base / "build.json", receipt_sha)
    lineage = runpy.run_path(str(base / "build_candidate.py"))
    wip26 = lineage["PREV"]
    wip25 = wip26["PREV"]
    inherited, manifests, original, expected, _, _, _, _ = wip25["PREV"]["inputs"]()
    previous = inherited["sha256"]
    for folder, executable, sha in ((wip25["BASE"], wip25["PARENT"], wip25["RECEIPT"]),
                                     (wip26["BASE"], wip26["PARENT"], wip26["RECEIPT"]),
                                     (lineage["BASE"], lineage["PARENT"], lineage["RECEIPT"]),
                                     (base, PINS["wip27"], receipt_sha)):
        ancestor = manifest(folder / "build.json", sha)
        need(ancestor["sha256"] == executable and ancestor["parent"] == previous, "Wrong WIP27 lineage")
        expected.update(ancestor["sources"])
        previous = executable
    response = base / "objects/link.rsp"
    pinned(response, parent["response_sha256"])
    objects = read_objects(response, 736)
    overlay = manifest(base / "objects/overlay.json", parent["overlay_sha256"])
    paths = {Path(row["name"]).relative_to(original).as_posix(): Path(row["external-contents"])
             for row in overlay["roots"]}
    with ThreadPoolExecutor(max_workers=4) as workers:
        list(workers.map(lambda item: pinned(item[1], expected[item[0]]), paths.items()))
    executable = base / "ocarina-resource-lookup.exe"
    pinned(executable, PINS["wip27"])
    commands = manifests["partial"]["compile"] | manifests["flags"]["compile"]
    return (original, paths, {}, overlay, response, objects, commands, commands["vk_exec.c"],
            manifests["flags"]["link"], executable, receipt_sha, expected)


def link_args(flags, response, output):
    args = [arg for arg in flags if not arg.startswith("-Wl,-Map,") and arg != "-Wl,--trace"]
    args[args.index("-o") + 1] = str(output)
    args[next(i for i, arg in enumerate(args) if arg.startswith("@"))] = "@" + str(response)
    return args


def pe_identity(path):
    # GNU ld stamps the COFF and export directories and recomputes the PE checksum.
    with path.open("rb") as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as data:
        offset, = struct.unpack_from("<I", data, 0x3C)
        need(data[offset:offset + 4] == b"PE\0\0", f"Invalid PE image: {path}")
        count, = struct.unpack_from("<H", data, offset + 6)
        optional_size, = struct.unpack_from("<H", data, offset + 20)
        optional = offset + 24
        need(data[optional:optional + 2] == b"\x0b\x02", f"Expected PE32+ image: {path}")
        export_rva, = struct.unpack_from("<I", data, optional + 112)
        suppressed = [(offset + 8, offset + 12), (offset + 88, offset + 92)]
        for section in range(count):
            header = optional + optional_size + 40 * section
            rva, size, raw = struct.unpack_from("<III", data, header + 12)
            if rva <= export_rva < rva + size:
                time = raw + export_rva - rva + 4
                suppressed.append((time, time + 4))
                break
        need(len(suppressed) == 3, f"Missing PE export timestamp: {path}")
        sha = hashlib.sha256()
        view = memoryview(data)
        try:
            pos = 0
            for start, end in sorted(suppressed):
                sha.update(view[pos:start])
                pos = end
            sha.update(view[pos:])
        finally:
            view.release()
        return sha.hexdigest()


def compile_one(unit, original, aliases, flags, vfs, env, where):
    obj = where / ("rt_" + Path(unit).stem + ".o")
    dep = obj.with_suffix(".d")
    args = list(flags)
    for flag, val in (("-o", obj), ("-MF", dep), ("-ivfsoverlay", vfs)):
        args[args.index(flag) + 1] = str(val)
    args[-1] = str(aliases.get(unit, original / unit))
    subprocess.run(args, env=env, check=True)
    deps = dep.read_text().replace("\\ ", " ").replace("\\", "/")
    return obj, deps, args


def build(arm, mode):
    out = HERE / ("build-" + arm)
    out.mkdir(exist_ok=True)
    print(f"Verifying archived inputs for {arm}", flush=True)
    (original, paths, aliases, overlay, response, objects, commands, default, flags, base_exe,
     receipt_sha, expected) = old_inputs(out) if arm == "next0" else wip_inputs()
    stage = HERE.parent / "stage" / ("next0-diagnostic.exe" if arm == "next0" else "wip27.exe")
    pinned(stage, PINS[arm])
    if mode == "prepare":
        return
    clang = Path(default[0])
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"],
               TEMP=str(out), TMP=str(out))
    base_vfs = out / "base-overlay.json"
    save(base_vfs, dict(overlay, roots=mapped(paths, original)))
    link_basename = "ocarina.exe" if arm == "next0" else "ocarina-resource-lookup-link-output.exe"
    with tempfile.TemporaryDirectory(prefix="control-", dir=out) as temp:
        control = Path(temp) / link_basename
        base_link = link_args(flags, response, control)
        subprocess.run(base_link, env=env, check=True)
        control_hash = digest(control)
        exact = control_hash == PINS[arm]
        if not exact and (arm != "next0" or pe_identity(control) != pe_identity(base_exe)):
            differing = out / "control-mismatch.exe"
            os.replace(control, differing)
            raise RuntimeError(f"Archived {arm} did not relink: {control_hash}. Retained {differing.name}.")
    proof = {"base_sha256": PINS[arm], "base_response_sha256": digest(response),
             "base_receipt_sha256": receipt_sha, "control_link_sha256": control_hash,
             "control_link_match": "exact" if exact else "except COFF and export timestamps and PE checksum",
             "control_link_command": base_link, "base_objects": len(objects), "game_run": False}
    save(out / "control-receipt.json", proof)
    (out / "control-mismatch.exe").unlink(missing_ok=True)
    print(f"{arm} control link reproduced {proof['control_link_match']}", flush=True)
    if mode == "verify":
        return

    source = HERE / "source" / arm
    changes = {file.relative_to(source).as_posix(): file for file in (source / "runtime").rglob("*")
               if file.is_file()}
    hook_receipt = source / "hook-inputs.json"
    hook_inputs = json.loads(hook_receipt.read_bytes())
    need(set(hook_inputs) == {Path(name).name for name in changes if name.endswith(".c")},
         "Hook input receipt does not cover all changed C files")
    for basename, sha in hook_inputs.items():
        name = "runtime/" + basename
        archived = paths[name].read_bytes().replace(b"\r\n", b"\n") if arm == "next0" else b""
        need(expected[name] == sha or hashlib.sha256(archived).hexdigest() == sha,
             f"Hook input differs from the pinned {arm} source: {name}")
    changes[RECORDER] = HERE / Path(RECORDER).name
    hashes = {name: digest(file) for name, file in changes.items()}
    need(all(expected.get(name) != sha for name, sha in hashes.items()), "Overlay contains unchanged inputs")
    final = paths | changes
    affected_units = runpy.run_path(str(MATCH / "ordered-successor/build_candidate.py"))["affected_units"]
    units = affected_units(final, changes, objects)
    need(units and all(not name.endswith(".c") or name in units for name in changes),
         f"Unexpected affected linked units: {units}")
    print(f"{arm} affected linked units: {', '.join(units)}", flush=True)
    paths_vfs = mapped(final, original)
    for name in aliases.keys() & changes.keys():
        paths_vfs.append({"type": "file", "name": aliases[name].as_posix(),
                          "external-contents": changes[name].as_posix()})
    vfs = out / "overlay.json"
    save(vfs, dict(overlay, roots=paths_vfs))
    observed, compiled = set(), {}

    def compile_unit(unit):
        return compile_one(unit, original, aliases, commands.get(Path(unit).name, default), vfs, env, out)

    with ThreadPoolExecutor(max_workers=2) as workers:
        for unit, (obj, deps, cmd) in zip(units, workers.map(compile_unit, units), strict=True):
            index, = (i for i, path in enumerate(objects) if path.name == obj.name)
            old = objects[index]
            objects[index] = obj
            compiled[unit] = {"base": str(old), "base_sha256": digest(old),
                              "diagnostic": str(obj), "diagnostic_sha256": digest(obj), "command": cmd}
            observed.update(name for name in hashes if
                            (original / name).as_posix() in deps or
                            (name in aliases and aliases[name].as_posix() in deps))
    need(observed == changes.keys(), f"Missing overlay dependencies: {sorted(changes.keys() - observed)}")
    rsp = out / "link.rsp"
    rsp.write_text("\n".join(f'"{path.as_posix()}"' for path in objects) + "\n", encoding="utf-8")
    exe = out / f"{arm}-paired-guest.exe"
    tool = runpy.run_path(str(MATCH / "finite-handles/build_candidate.py"))["imports"]
    objdump = clang.with_name("objdump.exe")
    with tempfile.TemporaryDirectory(prefix="candidate-", dir=out) as temp:
        temporary = Path(temp) / link_basename
        command = link_args(flags, rsp, temporary)
        subprocess.run(command, env=env, check=True)
        need(tool(temporary, objdump, env) == tool(base_exe, objdump, env), "Executable imports changed")
        for name, sha in hashes.items():
            pinned(changes[name], sha)
        # A Windows tempfile directory has a private ACL. Publish into the workspace's ACL.
        readable = out / "publishing.exe"
        shutil.copyfile(temporary, readable)
        os.replace(readable, exe)
    proof.update(exe=str(exe), sha256=digest(exe), compile_objects=compiled,
                 unchanged_objects=len(objects) - len(compiled), source_sha256=hashes,
                 hook_inputs_sha256=digest(hook_receipt), link_command=command,
                 response_sha256=digest(rsp), overlay_sha256=digest(vfs))
    save(out / "build-receipt.json", proof)
    print(f"{exe} SHA256 {proof['sha256']}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("arm", choices=PINS)
    parser.add_argument("--mode", choices=("prepare", "verify", "build"), default="build")
    args = parser.parse_args()
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    build(args.arm, args.mode)
