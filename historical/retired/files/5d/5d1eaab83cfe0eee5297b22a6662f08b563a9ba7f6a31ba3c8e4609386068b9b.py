"""Verify the terminal texture proof checkpoint before building its scoped receipt correction."""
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
ROOT = OUT.parent / "combined-next7-exact-args"
FINITE = OUT.parent / "diagnostic-next7-graphics-finite"
BASE = OUT.parent / "diagnostic-next7-graphics-texture-proof"
import sys
sys.path.insert(0, str(OUT))
if len(sys.argv) != 3:
    raise SystemExit("Usage: build_variant.py BASE_EXE_SHA BASE_ARCHIVE_SHA")
BASE_EXE_SHA, BASE_ARCHIVE_SHA = sys.argv[1:]
CHANGES = ("runtime/vk_texture.c",)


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
parent = json.loads((BASE / "verified-build.json").read_text())
assert parent["sha256"] == BASE_EXE_SHA and parent["diagnostic_overlay"] is True
finite = json.loads((FINITE / "verified-build.json").read_text())
finite_archive = FINITE / "source-checkpoint.zip"
assert digest(finite_archive) == parent["base_source_archive_sha256"]
assert digest(FINITE / "candidate/ocarina.exe") == finite["sha256"] == parent["base_executable_sha256"]
root_archive = ROOT / "source-checkpoint.zip"
assert digest(root_archive) == finite["base_source_archive_sha256"]
assert digest(ROOT / "candidate/ocarina.exe") == finite["base_executable_sha256"]
with zipfile.ZipFile(root_archive) as z:
    assert z.testzip() is None
    record = json.loads(z.read("inputs-before.json"))
    accepted = json.loads(z.read("verified-build.json"))
    assert accepted["sha256"] == finite["base_executable_sha256"] and accepted["diagnostic_overlay"] is False
needed = {p: sha for p, sha in record["worktree_paths"].items()
          if sha is not None and (p.startswith("runtime/") or p == "tools/make_game.py")}
for checkpoint, layer in ((finite_archive, finite), (base_archive, parent)):
    with zipfile.ZipFile(checkpoint) as z:
        assert z.testzip() is None and json.loads(z.read("verified-build.json")) == layer
        for name, edit in layer["edits"].items():
            assert edit["original_source"] == needed[name]
            assert digest_bytes(z.read(name)) == edit["edited_source"]
            needed[name] = edit["edited_source"]
for name, sha in needed.items():
    data = (BASE / "archived-input" / name).read_bytes()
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
prior_paths = [Path(item.strip('"')) for item in (FINITE / "candidate/link.rsp").read_text().splitlines() if item]
assert len(prior_paths) == len(paths)
edited_objects = {"rt_" + Path(name).stem + ".o": e for name, e in parent["edits"].items()}
original_objects = {str(p): digest(p) for p in paths}
compiled = []
seen_edits = set()
for prior, current in zip(prior_paths, paths):
    assert digest(prior) == parent["original_objects"][str(prior)]
    if prior.parent in (ROOT / "candidate/objects", FINITE / "candidate"):
        compiled.append(current)
    if prior.name in edited_objects:
        assert current.parent == BASE / "candidate" and current.name == prior.name
        assert original_objects[str(current)] == edited_objects[prior.name]["edited_object"]
        seen_edits.add(prior.name)
    else:
        assert current == prior
assert seen_edits == set(edited_objects) and len(compiled) == accepted["runtime_objects"]
lifted = [p for p in paths if p not in compiled]
assert {str(p): original_objects[str(p)] for p in lifted} == record["generated_objects"]
reviewed = OUT / "texture-proof-reviewed.patch"
assert digest(reviewed) == "e9cae5e93aed25de60e6085bd6b06a7b74e20b3875a419d99ea5f6ab4be10f5b"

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
    assert digest_bytes(before) == "c93444ca1cf7601632ae4b5fdf4888957409ff764dc1c5d36f3a0f6545dc413e"
    subprocess.run(["git", "apply", "--check", "--no-index", str(reviewed)], cwd=source_dir, check=True)
    subprocess.run(["git", "apply", "--no-index", str(reviewed)], cwd=source_dir, check=True)
    after = src.read_bytes()
    assert digest_bytes(after) == "e47e9dd0227afe5515d79d25d5da3843433643661008728fa0bd0baeda9a9bcc"
    src.write_bytes(after)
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
evidence = dict(build="Scoped canonical texture receipt correction on verified terminal diagnostic", diagnostic_overlay=True,
                base=accepted["base"], version=accepted["version"], exe=str(exe), sha256=digest(exe),
                base_executable_sha256=BASE_EXE_SHA, base_source_archive_sha256=BASE_ARCHIVE_SHA,
                baseline_pe_normalized_sha256=normalized, original_objects=original_objects, external=record["external_inputs"],
                edits=edits, patch_sha256=digest_bytes(patch), commands=commands)
dump(OUT / "verified-build.json", evidence)
archive = OUT / "source-checkpoint.zip"
with zipfile.ZipFile(archive, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    z.writestr("probe-only.patch", patch)
    z.write(OUT / "verified-build.json", "verified-build.json")
    z.write(reviewed, reviewed.name)
    for name in edits:
        z.write(source_dir / name, name)
with zipfile.ZipFile(archive) as z:
    assert z.testzip() is None and digest_bytes(z.read("probe-only.patch")) == evidence["patch_sha256"]
    assert all(digest_bytes(z.read(name)) == entry["edited_source"] for name, entry in edits.items())
dump(OUT / "checkpoint-verification.json", dict(head=accepted["base"], diagnostic_overlay=True,
     archive_sha256=digest(archive), exe_sha256=evidence["sha256"], base_executable_sha256=BASE_EXE_SHA))
print("Graphics manifest diagnostic", evidence["sha256"], "patch", evidence["patch_sha256"], "archive", digest(archive))
