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
import tempfile
import zipfile

import sys
if len(sys.argv) != 2:
    raise SystemExit("Usage: build_checkpoint_diagnostic.py diagnostic.json")
SPEC = Path(sys.argv[1]).resolve(strict=True)
OUT = SPEC.parent
REPO = OUT.parents[1]
recorded_spec = json.loads(SPEC.read_text())
chain = [(OUT.parent / l["directory"], l["exe_sha256"], l["archive_sha256"]) for l in recorded_spec["chain"]]
assert all(d.parent == OUT.parent and d.is_dir() for d, _, _ in chain)
ROOT, root_exe, root_source = chain[0]
BASE, BASE_EXE_SHA, BASE_ARCHIVE_SHA = chain[-1]
private_store = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")
artifact_root = private_store / OUT.name if recorded_spec.get("private_artifacts") else OUT
if artifact_root != OUT:
    private_store.mkdir(exist_ok=True)
    assert private_store.resolve(strict=True) == private_store and not private_store.is_junction()
    assert artifact_root.parent == private_store
    artifact_root.mkdir(exist_ok=True)
    assert artifact_root.resolve(strict=True) == artifact_root and not artifact_root.is_junction()
CHANGES = tuple(recorded_spec["files"])
RECOMPILE = tuple(recorded_spec.get("recompile", CHANGES))
DEPENDENTS = recorded_spec.get("recompile_unchanged", {})
assert RECOMPILE and set(RECOMPILE) <= set(CHANGES) | set(DEPENDENTS)
assert all(name in RECOMPILE and name not in CHANGES and headers and
           all(p in CHANGES and p.endswith(".h") for p in headers)
           for name, headers in DEPENDENTS.items())
assert all(Path(n).parts[0] in {"runtime", "tools"} and ".." not in Path(n).parts for n in CHANGES)
assert all(Path(n).parts[0] == "runtime" and Path(n).suffix == ".c" for n in RECOMPILE)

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


source_dir = artifact_root / "archived-input"
source_dir.mkdir(exist_ok=True)
base_exe = None
previous_manifest = None
previous_executable = None
previous_archive = None
previous_paths = None
payload = {}
for directory, binary_hash, archive_hash in chain:
    manifest = json.loads((directory / "verified-build.json").read_text())
    checked = json.loads((directory / "checkpoint-verification.json").read_text())
    exe = Path(manifest["exe"])
    archive = Path(checked.get("archive", directory / "source-checkpoint.zip"))
    assert digest(exe) == binary_hash and digest(archive) == archive_hash
    assert checked["exe_sha256"] == binary_hash and checked["archive_sha256"] == archive_hash
    response = exe.parent / "link.rsp"
    link_paths = [Path(item.strip('"')) for item in response.read_text().splitlines() if item]
    assert len(link_paths) == len(set(link_paths))
    with zipfile.ZipFile(archive) as z:
        assert z.testzip() is None
        layer = json.loads(z.read("verified-build.json"))
        assert layer == manifest
        assert layer["sha256"] == binary_hash
        if previous_manifest is None:
            assert layer["diagnostic_overlay"] is False
            record = json.loads(z.read("inputs-before.json"))
            accepted = layer
            needed = {p: sha for p, sha in record["worktree_paths"].items()
                      if sha is not None and (p.startswith("runtime/") or p == "tools/make_game.py" or p in CHANGES or p in recorded_spec.get("generator_inputs", []))}
            available = set(z.namelist())
            for path, sha in needed.items():
                member = "worktree/" + path
                if member in available:
                    payload[path] = z.read(member)
                    assert digest_bytes(payload[path]) == sha, path
        else:
            assert layer["diagnostic_overlay"] is True
            assert layer["base_executable_sha256"] == previous_executable
            assert layer["base_source_archive_sha256"] == previous_archive
            assert len(link_paths) == len(previous_paths)
            object_edits = {"rt_" + Path(name).stem + ".o": e for name, e in layer["edits"].items() if "edited_object" in e}
            seen = set()
            assert {str(path): digest(path) for path in previous_paths} == layer["original_objects"]
            for old, new in zip(previous_paths, link_paths):
                if old.name in object_edits and new.parent == exe.parent:
                    assert new.name == old.name and digest(new) == object_edits[old.name]["edited_object"]
                    seen.add(old.name)
                else:
                    assert old == new
            assert seen == set(object_edits)
            for path, edit in layer["edits"].items():
                base_source = needed.get(path, record["worktree_paths"].get(path))
                assert edit["original_source"] == base_source, path
                payload[path] = z.read(path)
                assert digest_bytes(payload[path]) == edit["edited_source"]
                needed[path] = edit["edited_source"]
    previous_manifest, previous_executable, previous_archive, previous_paths = layer, binary_hash, archive_hash, link_paths
    base_exe = exe

for name, sha in needed.items():
    if name in payload:
        data = payload[name]
    else:
        data = None
        base_artifacts = Path(previous_manifest.get("artifact_root", BASE))
        for path in (base_artifacts / "archived-input" / name, REPO / name):
            if path.is_file() and digest(path) == sha:
                data = path.read_bytes()
                break
        if data is None:
            data = subprocess.check_output(["git", "show", f"{record['head']}:{name}"], cwd=REPO)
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

candidate = artifact_root / "candidate"
candidate.mkdir(exist_ok=True)
virtual_repo = Path(record.get("build_files", REPO))
if virtual_repo != REPO:
    assert virtual_repo == Path(accepted["artifact_root"]) / "worktree-frozen"
    assert virtual_repo.resolve(strict=True) == virtual_repo and not virtual_repo.is_junction()
rt = virtual_repo / "runtime"
overlay = OUT / "archived-source-overlay.json"
def write_vfs(names):
    dump(overlay, {"version": 0, "case-sensitive": False, "use-external-names": False, "roots": [
        {"type": "file",  "name": (virtual_repo / name).as_posix(), "external-contents": (source_dir / name).as_posix()}
        for name in sorted(names) if name.startswith("runtime/")
    ]})

write_vfs(needed)
headers = REPO.parents[1] / "build/save-thumbnail-test"
game = Path("F:/Games/2X2Navi/build-cache")
includes = [rt, headers, headers / "ui", rt / "third_party/imgui", game / "lift", game / "gen", tc / "include/vma"]

base_rsp = base_exe.parent / "link.rsp"
paths = previous_paths
compiled = [p for p in paths if str(p) not in record["generated_objects"]]
assert len(paths) == len(compiled) + accepted["lifted_game_objects"] and len(compiled) == accepted["runtime_objects"]
original_objects = {str(p): digest(p) for p in paths}
assert {str(p): original_objects[str(p)] for p in paths if p not in compiled} == record["generated_objects"]
reviewed = OUT / recorded_spec["patch"]
assert reviewed.parent == OUT and digest(reviewed) == recorded_spec["patch_sha256"]
stat = subprocess.check_output(["git", "apply", "--numstat", "--no-index", str(reviewed)], cwd=REPO, text=True)
assert {line.split("\t", 2)[2] for line in stat.splitlines()} == set(CHANGES)
def compile_command(src, output):
    return [str(clang), "-c", "-std=gnu11", "-O2", "-fno-strict-aliasing", "-w",
            "-ivfsoverlay", str(overlay),
            *["-I" + str(p) for p in includes], "-o", str(output), str(virtual_repo / src.relative_to(source_dir))]

def link_command(output, response):
    return [str(clangxx), "-Wl,--stack,16777216", "-o", str(output), "@" + str(response),
            "-L", str(tc / "lib"), *windows_link_libs[0]]

baseline_scratch = Path(tempfile.mkdtemp(prefix="base-relinked-", dir=artifact_root))
base_relinked = baseline_scratch / "ocarina.exe"
baseline_outputs = [base_relinked]
base_link = link_command(base_relinked, base_rsp)
subprocess.run(base_link, env=env, check=True)
normalized = normalized_pe_digest(base_exe)
assert normalized_pe_digest(base_relinked) == normalized
edits = {}
replacement = {}
commands = [base_link]
diffs = []
for name in RECOMPILE:
    src = source_dir / name
    object_name = "rt_" + src.stem + ".o"
    matches = [p for p in compiled if p.name == object_name]
    assert len(matches) == 1
    old = matches[0]
    raw = baseline_scratch / object_name
    baseline_outputs.append(raw)
    cmd = compile_command(src, raw)
    subprocess.run(cmd, env=env, check=True)
    commands.append(cmd)
    original_normalized = normalized_object_digest(old)
    assert original_normalized == normalized_object_digest(raw), name
    edits[name] = dict(original_object=digest(old), reproduced_object=digest(raw),
                       original_normalized=original_normalized)
    if name in DEPENDENTS:
        original_source = needed[name]
        assert digest(src) == original_source
        edits[name].update(original_source=original_source, edited_source=original_source,
                           rebuilt_for_headers=DEPENDENTS[name])
    replacement[old] = candidate / object_name

before = {}
for name in CHANGES:
    src = source_dir / name
    expected = recorded_spec["files"][name]["original"]
    if expected is None:
        assert name not in needed and not src.exists()
        before[name] = b""
    else:
        before[name] = src.read_bytes()
        assert digest_bytes(before[name]) == expected
sys.path.insert(0, str(REPO / "build"))
from diagnostic_overlay_apply import apply_reviewed_patch
apply_reviewed_patch(source_dir, reviewed, CHANGES)

for name in CHANGES:
    src = source_dir / name
    after = src.read_bytes()
    eol = recorded_spec["files"][name].get("eol")
    if eol:
        assert eol in {"lf", "crlf"}
        after = after.replace(b"\r\n", b"\n")
        if eol == "crlf":
            after = after.replace(b"\n", b"\r\n")
        src.write_bytes(after)
    payload_path = recorded_spec["files"][name].get("payload")
    if payload_path:
        reviewed_payload = Path(payload_path).resolve(strict=True)
        assert reviewed_payload.is_relative_to(REPO / "build")
        exact = reviewed_payload.read_bytes()
        assert exact.replace(b"\r\n", b"\n") == after.replace(b"\r\n", b"\n"), name
        after = exact
        src.write_bytes(after)
    assert digest_bytes(after) == recorded_spec["files"][name]["result"], name
    edits.setdefault(name, {}).update(original_source=recorded_spec["files"][name]["original"],
                                    edited_source=digest_bytes(after))
    diffs.extend(difflib.unified_diff(before[name].decode().splitlines(keepends=True), after.decode().splitlines(keepends=True),
                                     "a/" + name, "b/" + name))
write_vfs(set(needed) | set(CHANGES))

for script_name, header_name in recorded_spec.get("generated_headers", {}).items():
    generated = subprocess.check_output(
        [sys.executable, "-B", "-c",
         "import runpy,sys; sys.path.insert(0,sys.argv[1]); sys.stdout.buffer.write(runpy.run_path(sys.argv[2])['HEADER'].encode())",
         str(source_dir / "tools"), str(source_dir / script_name)], cwd=source_dir)
    assert generated == (source_dir / header_name).read_bytes(), header_name

for name in RECOMPILE:
    src = source_dir / name
    new = candidate / ("rt_" + src.stem + ".o")
    cmd = compile_command(src, new)
    subprocess.run(cmd, env=env, check=True)
    commands.append(cmd)
    edits[name]["edited_object"] = digest(new)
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
assert all(digest(source_dir / name) == edits[name]["edited_source"] for name in CHANGES)
assert normalized_pe_digest(exe) != normalized
evidence = dict(build=recorded_spec["label"], diagnostic_overlay=True, artifact_root=str(artifact_root),
                base=accepted["base"], version=accepted["version"], exe=str(exe), sha256=digest(exe),
                base_executable_sha256=BASE_EXE_SHA, base_source_archive_sha256=BASE_ARCHIVE_SHA,
                baseline_pe_normalized_sha256=normalized, original_objects=original_objects, external=record["external_inputs"],
                edits=edits, patch_sha256=digest_bytes(patch), commands=commands)
dump(OUT / "verified-build.json", evidence)
archive = artifact_root / "source-checkpoint.zip"
with zipfile.ZipFile(archive, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    z.writestr("probe-only.patch", patch)
    z.write(OUT / "verified-build.json", "verified-build.json")
    z.write(reviewed, reviewed.name)
    z.write(SPEC, SPEC.name)
    for name in edits:
        z.write(source_dir / name, name)
with zipfile.ZipFile(archive) as z:
    assert z.testzip() is None and digest_bytes(z.read("probe-only.patch")) == evidence["patch_sha256"]
    assert all(digest_bytes(z.read(name)) == entry["edited_source"] for name, entry in edits.items())
checkpoint = dict(head=accepted["base"], diagnostic_overlay=True,
    archive=str(archive), archive_sha256=digest(archive), exe_sha256=evidence["sha256"], base_executable_sha256=BASE_EXE_SHA)
dump(OUT / "checkpoint-verification.json", checkpoint)
if artifact_root != OUT:
    dump(artifact_root / "checkpoint-verification.json", checkpoint)
    dump(artifact_root / "verified-build.json", evidence)
# Baseline bytes were used only to prove reproducibility. Keep the published receipts and linked candidate.
try:
    for output in baseline_outputs:
        output.unlink(missing_ok=True)
    baseline_scratch.rmdir()
except OSError as error:
    print(f"Verified diagnostic left baseline scratch at {baseline_scratch} ({error})", file=sys.stderr)
print("Verified diagnostic", evidence["sha256"], "patch", evidence["patch_sha256"], "archive", digest(archive))
