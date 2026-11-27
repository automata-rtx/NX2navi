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
BASE = OUT.parent / "combined-next7-cpu-results"
BASE_EXE_SHA = "7ffbcf20d4447a36a8eb376c0a800bc17e8769746894011b676c50ab953440d2"
BASE_ARCHIVE_SHA = "72cb6df255101e792de4a1dc8d4e5ebe5101df2bcdc3bab03e745b7f35fb26c3"
SRC = "runtime/vk_exec_draw.c"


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
              if sha is not None and (p.startswith("runtime/") or p == "tools/make_game.py")}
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
rt = source_dir / "runtime"
headers = REPO.parents[1] / "build/save-thumbnail-test"
game = Path("F:/Games/2X2Navi/build-cache")
includes = [rt, headers, headers / "ui", rt / "third_party/imgui", game / "lift", game / "gen", tc / "include/vma"]
src = source_dir / SRC
original = src.read_bytes()

base_rsp = BASE / "candidate/link.rsp"
paths = [Path(item.strip('"')) for item in base_rsp.read_text().splitlines() if item]
assert len(paths) == accepted["runtime_objects"] + accepted["lifted_game_objects"]
assert len(set(paths)) == len(paths)
compiled = [p for p in paths if p.parent == BASE / "candidate/objects"]
lifted = [p for p in paths if p not in compiled]
assert len(compiled) == accepted["runtime_objects"] and len(lifted) == accepted["lifted_game_objects"]
all_original_objects = {str(p): digest(p) for p in paths}
assert {str(p): all_original_objects[str(p)] for p in lifted} == record["generated_objects"]
old_objects = [p for p in compiled if p.name == "rt_vk_exec_draw.o"]
assert len(old_objects) == 1
old_object = old_objects[0]

def compile_command(output):
    return [str(clang), "-c", "-std=gnu11", "-O2", "-fno-strict-aliasing", "-w",
            *["-I" + str(p) for p in includes], "-o", str(output), str(src)]


def link_command(output, response):
    return [str(clangxx), "-Wl,--stack,16777216", "-o", str(output), "@" + str(response),
            "-L", str(tc / "lib"), *windows_link_libs[0]]


reproduced = OUT / "base-rt_vk_exec_draw.o"
base_compile = compile_command(reproduced)
subprocess.run(base_compile, env=env, check=True)
original_object_id = normalized_object_digest(old_object)
assert normalized_object_digest(reproduced) == original_object_id, "Archived draw object failed COFF reproduction"
base_relinked = OUT / "base-relinked/ocarina.exe"
base_relinked.parent.mkdir(exist_ok=True)
base_link = link_command(base_relinked, base_rsp)
subprocess.run(base_link, env=env, check=True)
original_link_id = normalized_pe_digest(base_exe)
assert normalized_pe_digest(base_relinked) == original_link_id, "Original object set failed PE relink"

first = b"    VkDescriptorSet set = pool_sync_draw_resolve(ex);\r\n"
second = b"        PC_TIME(cx, PCT_POOL, prep_pool_start);\r\n        if (vk_exec_recording_failed()) {\r\n"
assert original.count(first) == 1 and original.count(second) == 1
patched = original.replace(first, first + b"    if (vk_texture_deferred()) return VK_NULL_HANDLE;\r\n")
patched = patched.replace(second, second.replace(b"if (vk_exec_recording_failed())",
                                                b"if (vk_texture_deferred() || vk_exec_recording_failed())"))
patch = "".join(difflib.unified_diff(original.decode().splitlines(keepends=True), patched.decode().splitlines(keepends=True),
                                     "a/" + SRC, "b/" + SRC)).encode()
(OUT / "manifest-deferral.patch").write_bytes(patch)
src.write_bytes(patched)
new_object = candidate / old_object.name
variant_compile = compile_command(new_object)
subprocess.run(variant_compile, env=env, check=True)
new_rsp = candidate / "link.rsp"
new_rsp.write_text("\n".join('"' + p.as_posix() + '"' for p in (new_object if p == old_object else p for p in paths)))
exe = candidate / "ocarina.exe"
variant_link = link_command(exe, new_rsp)
subprocess.run(variant_link, env=env, check=True)
assert normalized_pe_digest(exe) != original_link_id
assert all(digest(Path(name)) == sha for name, sha in record["external_inputs"].items())
assert all(digest(Path(name)) == sha for name, sha in all_original_objects.items())
assert all(digest(source_dir / name) == (digest_bytes(patched) if name == SRC else sha) for name, sha in needed.items())
evidence = dict(
    build="Diagnostic manifest deferral only",
    diagnostic_overlay=True,
    base=accepted["base"],
    version=accepted["version"],
    exe=str(exe),
    sha256=digest(exe),
    base_executable_sha256=BASE_EXE_SHA,
    base_source_archive_sha256=BASE_ARCHIVE_SHA,
    base_reproduction_pe_normalized_sha256=original_link_id,
    base_rsp_sha256=digest(base_rsp),
    reconstructed_files=len(needed),
    external_inputs=record["external_inputs"],
    compiler_version=version,
    original_objects=all_original_objects,
    touched_source=SRC,
    original_source_sha256=digest_bytes(original),
    variant_source_sha256=digest_bytes(patched),
    patch_sha256=digest_bytes(patch),
    original_object_sha256=digest(old_object),
    reproduced_object_sha256=digest(reproduced),
    original_object_normalized_sha256=original_object_id,
    variant_object_sha256=digest(new_object),
    variant_rsp_sha256=digest(new_rsp),
    commands=[base_compile, base_link, variant_compile, variant_link],
)
dump(OUT / "verified-build.json", evidence)
archive = OUT / "source-checkpoint.zip"
with zipfile.ZipFile(archive, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    z.writestr("manifest-deferral.patch", patch)
    z.writestr(SRC, patched)
    z.write(OUT / "verified-build.json", "verified-build.json")
    z.write(OUT / "reconstructed-inputs.json", "reconstructed-inputs.json")
with zipfile.ZipFile(archive) as z:
    assert z.testzip() is None
    assert digest_bytes(z.read(SRC)) == evidence["variant_source_sha256"]
    assert digest_bytes(z.read("manifest-deferral.patch")) == evidence["patch_sha256"]
dump(OUT / "checkpoint-verification.json", dict(
    head=accepted["base"], diagnostic_overlay=True, archive_sha256=digest(archive), exe_sha256=evidence["sha256"],
    base_executable_sha256=BASE_EXE_SHA, base_source_archive_sha256=BASE_ARCHIVE_SHA,
))
print("Verified the original object except COFF timestamp and the original relink except documented PE metadata")
for key in ("original_source_sha256", "variant_source_sha256", "patch_sha256", "original_object_sha256",
            "variant_object_sha256", "sha256"):
    print(key, evidence[key])
print("variant_archive_sha256", digest(archive))
