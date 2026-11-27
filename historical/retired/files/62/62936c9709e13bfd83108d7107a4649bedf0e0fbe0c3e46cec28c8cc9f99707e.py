"""Reproduce the accepted draw object and PE link before building the two-line manifest diagnostic."""
import ast
import difflib
import hashlib
import json
import mmap
import os
from pathlib import Path
import struct
import subprocess
import zipfile

OUT = Path(__file__).resolve().parent
REPO = OUT.parents[1]
BASE = OUT.parent / "combined-next7-native-sample"
import sys
sys.path.insert(0, str(OUT))
if len(sys.argv) != 3:
    raise SystemExit("Usage: build_variant.py BASE_EXE_SHA BASE_ARCHIVE_SHA")
BASE_EXE_SHA, BASE_ARCHIVE_SHA = sys.argv[1:]
from patch_inputs import CHANGES, AUXILIARY, patched, verify_generated


def digest_bytes(data):
    return hashlib.sha256(data).hexdigest()


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def dump(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")

def normalized_object_digest(path):
    data = path.read_bytes()
    assert struct.unpack_from("<H", data)[0] == 0x8664
    return digest_bytes(data[:4] + b"\0" * 4 + data[8:])


def normalized_pe_digest(path):
    """Exclude only the COFF timestamp, PE checksum and export timestamp."""
    with path.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as pe:
        nt = struct.unpack_from("<I", pe, 0x3C)[0]
        assert pe[nt:nt + 4] == b"PE\0\0"
        sections = struct.unpack_from("<H", pe, nt + 6)[0]
        opt_size = struct.unpack_from("<H", pe, nt + 20)[0]
        opt = nt + 24
        assert struct.unpack_from("<H", pe, opt)[0] == 0x20B  # PE32+
        export_rva = struct.unpack_from("<I", pe, opt + 112)[0]
        offsets = [nt + 8, opt + 64]
        for i in range(sections):
            start = opt + opt_size + i * 40
            va, raw_size, offset = struct.unpack_from("<III", pe, start + 12)
            if va <= export_rva < va + raw_size:
                assert pe[start:start + 8].rstrip(b"\0") == b".edata"
                offsets.append(offset + export_rva - va + 4)
        assert len(offsets) == 3
        h = hashlib.sha256()
        begin = 0
        for off in sorted(offsets):
            h.update(pe[begin:off])
            h.update(b"\0" * 4)
            begin = off + 4
        h.update(pe[begin:])
        return h.hexdigest()


base_exe = BASE / "candidate/ocarina.exe"
base_archive = BASE / "source-checkpoint.zip"
assert digest(base_exe) == BASE_EXE_SHA
assert digest(base_archive) == BASE_ARCHIVE_SHA
source_dir = OUT / "archived-input"
source_dir.mkdir(exist_ok=True)
with zipfile.ZipFile(base_archive) as z:
    assert z.testzip() is None
    record = json.loads(z.read("inputs-before.json"))
    accepted = json.loads(z.read("verified-build.json"))
    assert accepted["sha256"] == BASE_EXE_SHA and accepted["diagnostic_overlay"] is False
    archived = set(z.namelist())
    needed = {p: sha for p, sha in record["worktree_paths"].items()
              if sha is not None and (p.startswith("runtime/") or p in {"tools/make_game.py", "tools/make_sample_restore_probe.py", "tools/make_dlaa_mask.py"})}
    for name, sha in needed.items():
        member = "worktree/" + name
        data = z.read(member) if member in archived else (REPO / name).read_bytes()
        assert digest_bytes(data) == sha, name
        path = source_dir / name
        assert path.is_relative_to(source_dir)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
dump(OUT / "reconstructed-inputs.json", needed)
for name, sha in record["external_inputs"].items():
    assert digest(Path(name)) == sha, name

tc = Path(accepted["compiler"]).parent.parent
clang, clangxx = tc / "bin/clang.exe", tc / "bin/clang++.exe"
env = dict(os.environ, PATH=str(tc / "bin") + os.pathsep + os.environ.get("PATH", ""))
version = subprocess.check_output([clang, "--version"], env=env, text=True).splitlines()
assert version == record["compiler_version"]
defs = ast.parse((source_dir / "tools/make_game.py").read_text(encoding="utf-8"))
windows_link_libs = []
for node in ast.walk(defs):
    if isinstance(node, ast.Assign) and any(isinstance(t, ast.Name) and t.id == "LINK_LIBS" for t in node.targets):
        libs = ast.literal_eval(node.value)
        if "-lvulkan-1" in libs:
            windows_link_libs.append(libs)
assert len(windows_link_libs) == 1

candidate = OUT / "candidate"
candidate.mkdir(exist_ok=True)
rt = REPO / "runtime"
overlay = OUT / "archived-source-overlay.json"
dump(overlay, {"version": 0, "case-sensitive": False, "use-external-names": False, "roots": [
    {"type": "file", "name": (REPO / name).as_posix(), "external-contents": (source_dir / name).as_posix()}
    for name in needed if name.startswith("runtime/")
]})
headers = REPO.parents[1] / "build/save-thumbnail-test"
game = Path("F:/Games/2X2Navi/build-cache")
includes = [rt, headers, headers / "ui", rt / "third_party/imgui", game / "lift", game / "gen", tc / "include/vma"]

base_rsp = BASE / "candidate/link.rsp"
paths = [Path(item.strip('"')) for item in base_rsp.read_text().splitlines() if item]
assert len(paths) == accepted["runtime_objects"] + accepted["lifted_game_objects"] and len(set(paths)) == len(paths)
compiled = [p for p in paths if p.parent == BASE / "candidate/objects"]
lifted = [p for p in paths if p not in compiled]
assert len(compiled) == accepted["runtime_objects"] and len(lifted) == accepted["lifted_game_objects"]
original_objects = {str(p): digest(p) for p in paths}
assert {str(p): original_objects[str(p)] for p in lifted} == record["generated_objects"]

def compile_command(src, output):
    return [str(clang), "-c", "-std=gnu11", "-O2", "-fno-strict-aliasing", "-w",
            "-ivfsoverlay", str(overlay),
            *["-I" + str(p) for p in includes], "-o", str(output), str(REPO / src.relative_to(source_dir))]

def link_command(output, response):
    return [str(clangxx), "-Wl,--stack,16777216", "-o", str(output), "@" + str(response),
            "-L", str(tc / "lib"), *windows_link_libs[0]]

base_relinked = OUT / "base-relinked/ocarina.exe"
base_relinked.parent.mkdir(exist_ok=True)
base_link = link_command(base_relinked, base_rsp)
subprocess.run(base_link, env=env, check=True)
normalized = normalized_pe_digest(base_exe)
assert normalized_pe_digest(base_relinked) == normalized
edits = {}
replacement = {}
commands = [base_link]
diffs = []
for name in CHANGES:
    src = source_dir / name
    before = src.read_bytes()
    object_name = "rt_" + src.stem + ".o"
    matches = [p for p in compiled if p.name == object_name]
    assert len(matches) == 1
    old = matches[0]
    raw = OUT / ("base-" + object_name)
    cmd = compile_command(src, raw)
    subprocess.run(cmd, env=env, check=True)
    commands.append(cmd)
    original_normalized = normalized_object_digest(old)
    assert original_normalized == normalized_object_digest(raw), name
    after = patched(name, before)
    src.write_bytes(after)
    for auxiliary in AUXILIARY:
        include = source_dir / auxiliary
        original_include = include.read_bytes()
        changed_include = patched(auxiliary, original_include)
        include.write_bytes(changed_include)
        edits[auxiliary] = dict(original_source=digest_bytes(original_include), edited_source=digest_bytes(changed_include))
        diffs.extend(difflib.unified_diff(original_include.decode().splitlines(keepends=True),
                                         changed_include.decode().splitlines(keepends=True), "a/" + auxiliary, "b/" + auxiliary))
    verify_generated(source_dir)
    diffs.extend(difflib.unified_diff(before.decode().splitlines(keepends=True), after.decode().splitlines(keepends=True),
                                     "a/" + name, "b/" + name))
    new = candidate / object_name
    cmd = compile_command(src, new)
    subprocess.run(cmd, env=env, check=True)
    commands.append(cmd)
    edits[name] = dict(original_source=digest_bytes(before), edited_source=digest_bytes(after),
                      original_object=digest(old), reproduced_object=digest(raw),
                      original_normalized=original_normalized, edited_object=digest(new))
    replacement[old] = new
patch = "".join(diffs).encode()
(OUT / "probe-only.patch").write_bytes(patch)
new_rsp = candidate / "link.rsp"
new_rsp.write_text("\n".join('"' + replacement.get(p, p).as_posix() + '"' for p in paths))
exe = candidate / "ocarina.exe"
link = link_command(exe, new_rsp)
subprocess.run(link, env=env, check=True)
commands.append(link)
assert all(digest(Path(name)) == sha for name, sha in record["external_inputs"].items())
assert all(digest(Path(name)) == sha for name, sha in original_objects.items())
assert all(digest(source_dir / name) == (edits[name]["edited_source"] if name in edits else sha)
           for name, sha in needed.items())
assert normalized_pe_digest(exe) != normalized
evidence = dict(build="Binding-1 combined 2D sampled native probe fixture with corrected architecture-neutral reflection", diagnostic_overlay=True,
                base=accepted["base"], version=accepted["version"], exe=str(exe), sha256=digest(exe),
                base_executable_sha256=BASE_EXE_SHA, base_source_archive_sha256=BASE_ARCHIVE_SHA,
                baseline_pe_normalized_sha256=normalized, original_objects=original_objects, external=record["external_inputs"],
                edits=edits, patch_sha256=digest_bytes(patch), commands=commands)
dump(OUT / "verified-build.json", evidence)
archive = OUT / "source-checkpoint.zip"
with zipfile.ZipFile(archive, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    z.writestr("probe-only.patch", patch)
    z.write(OUT / "verified-build.json", "verified-build.json")
    z.write(OUT / "type3-reviewed.patch", "type3-reviewed.patch")
    z.write(OUT / "type3-reviewed-hashes.json", "type3-reviewed-hashes.json")
    for name in edits:
        z.write(source_dir / name, name)
with zipfile.ZipFile(archive) as z:
    assert z.testzip() is None and digest_bytes(z.read("probe-only.patch")) == evidence["patch_sha256"]
    assert all(digest_bytes(z.read(name)) == entry["edited_source"] for name, entry in edits.items())
dump(OUT / "checkpoint-verification.json", dict(head=accepted["base"], diagnostic_overlay=True,
     archive_sha256=digest(archive), exe_sha256=evidence["sha256"], base_executable_sha256=BASE_EXE_SHA))
print("Probe-only variant", evidence["sha256"], "patch", evidence["patch_sha256"], "archive", digest(archive))
