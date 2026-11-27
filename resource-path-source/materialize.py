"""Reconstruct an exact playable application source kit and isolate the normal Windows build."""

import argparse
from hashlib import file_digest, sha256
from io import BytesIO
import json
import os
from pathlib import Path, PurePosixPath
import re
import runpy
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
BASE = "3404fc6d636fdbdc60a8e93f49a6b3bcd1f284c6"
BASE_PATHS = ("runtime", "recomp", "tools", "VERSION", "LICENSE", "LICENSE-ADDITIONS",
              "THIRD_PARTY_NOTICES.md")
SOURCE_METADATA = ("VERSION", "tools/make_game.py", "tools/build_game.py", "tools/build_shaders.py")
GUEST_OBJECT = ("main_", "sdk_", "subsdk0_")
ENTRY = "tools/make_game.py"
GIB = 1 << 30
LIFT_PATH = "recomp/patches-v111.txt"
CACHED_LIFT_SOURCE = "7dcfb72b7067e2b182b12911c50889b007143c4e"
CACHED_LIFT_SOURCE_SHA = "83abc0da3d8ce1bcff46dbcc893b6cf7ead1665d020d29520e514799acf8632c"

def digest_bytes(raw):
    return sha256(raw).hexdigest()


def file_hash(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def save_json(path, data):
    path.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")


def paths_hash(root, allowed):
    return {name: file_hash(root / name) for name in allowed}


def safe_name(text):
    name = PurePosixPath(text)
    if (name.is_absolute() or not name.parts or name.as_posix() != text
            or any(part in (".", "..") or ":" in part or "\\" in part for part in name.parts)):
        raise ValueError(f"Unexpected kit path {text}")
    return text


def verified_path(root, relative):
    child = root / safe_name(relative)
    if child.resolve() != child or root not in child.parents:
        raise ValueError(f"Path leaves the kit: {relative}")
    return child


def load_entry(kit):
    return runpy.run_path(str(kit / ENTRY))


def build_headers(kit, manifest):
    shader_tool = runpy.run_path(str(kit / "tools/build_shaders.py"))
    pinned = {Path(name).name: (Path(name), digest) for name, digest in manifest["generated_or_external_inputs"].items()
              if Path(name).name.endswith("_spv.h") or Path(name).name in
              {"roboto_ttf.h", "smaa_area_tex.h", "smaa_search_tex.h"}}
    artifacts = {}
    for source, output in shader_tool["sources"](kit / "runtime"):
        if output.exists():
            raise ValueError(f"Generator output already occupied by source: {output.name}")
        output.parent.mkdir(parents=True, exist_ok=True)
        if output.name in pinned:
            path, expected = pinned[output.name]
            if file_hash(path) != expected:
                raise ValueError(f"Changed application-generated input {output.name}")
            shutil.copyfile(path, output)
        elif source.suffix == ".py":
            output.write_bytes(shader_tool["assembled_text"](source).encode("utf-8"))
        else:
            raise ValueError(f"Missing pinned generated application input {output.name}")
        artifacts[output.relative_to(kit).as_posix()] = file_hash(output)
    if shader_tool["stale"](kit / "runtime"):
        raise ValueError("The generated application inputs differ from the maintained source")
    return artifacts


def append_application_overrides(temporary, recovery, tracked, overrides, metadata):
    for name, raw in sorted(overrides.items()):
        if raw == tracked[name]:
            continue
        normalized, rule = recovery["line_endings"](raw)
        entry = {"base_sha256": digest_bytes(tracked[name]), "runtime_sha256": digest_bytes(raw), "endings": rule}
        metadata["patch_entries"][name] = entry
        if normalized != tracked[name]:
            recovery["write"](temporary / "before", name, tracked[name])
            recovery["write"](temporary / "after", name, normalized)
    result = subprocess.run(["git", "-c", "core.autocrlf=false", "diff", "--no-index", "--no-ext-diff",
                             "--no-renames", "--src-prefix=a/", "--dst-prefix=b/", "--", "before", "after"],
                            cwd=temporary, stdout=subprocess.PIPE, check=False)
    if result.returncode != 1:
        raise ValueError("The cumulative application change set is empty or invalid")
    lines = []
    for line in result.stdout.splitlines(keepends=True):
        if line.startswith((b"diff --git ", b"--- ", b"+++ ")):
            for side in (b"a/", b"b/"):
                for folder in (b"before/", b"after/"):
                    line = line.replace(side + folder, side)
        lines.append(line)
    return b"".join(lines)


def make_kit(stage, expected, name, cached_lift):
    sys.path.insert(0, str(HERE))
    from inventory import STAGE_04, blobs, checked_artifact, git, object_names, selected_paths, tree

    if (not name or safe_name(name) != name or "/" in name
            or not name.startswith("kit-")):
        raise ValueError("Source kit must be a named kit-* leaf of the private build audit")
    kit = verified_path(HERE, name)
    manifest, proof = checked_artifact(stage)
    if manifest["base"] != BASE or proof["exe_sha256"] != expected:
        raise ValueError("Measured artifact does not have the requested exact parent")
    exact = selected_paths(stage, manifest, SOURCE_METADATA)
    tracked = blobs({name: object_id for part in BASE_PATHS for name, object_id in tree(BASE, part).items()})
    runtime = {name: raw for name, (raw, _) in exact.items() if name.startswith("runtime/")}
    original = {name: raw for name, raw in tracked.items() if name.startswith("runtime/")}
    if set(original) - set(runtime) or any(tracked[name] != exact[name][0] for name in SOURCE_METADATA[1:]):
        raise ValueError("Selected source requires an unmodeled deletion or build-tool update")

    application = {"VERSION": exact["VERSION"][0]}
    lift = None
    if cached_lift is not None:
        lift_raw = git("show", f"{CACHED_LIFT_SOURCE}:{LIFT_PATH}")
        if digest_bytes(lift_raw) != CACHED_LIFT_SOURCE_SHA:
            raise ValueError("The verified authored lifter patch revision changed")
        layout = {}
        for name, expected_pin in manifest["generated_or_external_inputs"].items():
            path = Path(name)
            if path.name not in {"layout.h", "layout.json", "patches.h"}:
                continue
            candidate = cached_lift / "build-cache/lift" / path.name
            if file_hash(candidate) != expected_pin or file_hash(path) != expected_pin:
                raise ValueError(f"Installed lift input differs from tested checkpoint: {path.name}")
            layout[path.name] = expected_pin
        if len(layout) != 3:
            raise ValueError("Tested source manifest omitted a generated layout input")
        application[LIFT_PATH] = lift_raw
        lift = {"git_commit": CACHED_LIFT_SOURCE, "git_base_sha256": digest_bytes(tracked[LIFT_PATH]),
                "tested_source_sha256": CACHED_LIFT_SOURCE_SHA, "tested_layout": layout}
    kit.mkdir()
    recovery = runpy.run_path(str(STAGE_04 / "source-only/reconstruct.py"))
    tool = kit / "build"
    tool.mkdir()
    metadata = {"git_base": BASE, "artifact": proof["exe_sha256"], "verified_input_manifest": proof["input_manifest_sha256"],
                "verified_application_archive": proof["archive_sha256"], "entry": ENTRY,
                "version_base_sha256": digest_bytes(tracked["VERSION"]),
                "version_sha256": digest_bytes(exact["VERSION"][0]),
                "runtime_sha256": string_hash(runtime), "cached_lift": lift}
    patch = tool / "application.patch"
    with TemporaryDirectory(prefix="source-kit-", dir=HERE) as temporary:
        temporary = Path(temporary)
        recovery["make_patch"](temporary, original, runtime, metadata)
        patch.write_bytes(append_application_overrides(temporary, recovery, tracked, application, metadata))
    metadata["patch_sha256"] = file_hash(patch)
    recovery["apply_exact"](kit, original | {name: tracked[name] for name in application}, metadata, patch)

    for filename, raw in sorted(tracked.items()):
        if filename.startswith("runtime/") or filename in application:
            continue
        output = verified_path(kit, filename)
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_bytes(raw)
    all_sources = {**tracked, **runtime, **application}
    metadata["source_files"] = string_hash(all_sources)
    entry = load_entry(kit)
    actual = {obj for _, obj in entry["runtime_sources"]()}
    _, linked = object_names(stage, manifest)
    if linked != actual:
        raise ValueError(f"Normal compiler selection differs. Missing {sorted(linked - actual)}. Added {sorted(actual - linked)}")
    metadata["normal_runtime_objects"] = sorted(actual)
    metadata["generated_application_inputs"] = build_headers(kit, manifest)
    save_json(tool / "source-kit.json", metadata)
    verify_kit(kit)
    print(f"Verified {len(all_sources)} application sources, {len(actual)} ordinary runtime objects, source {expected[:8]}")


def string_hash(rows):
    return {name: digest_bytes(raw) for name, raw in sorted(rows.items())}


def verify_kit(kit, generated=True):
    tool = kit / "build"
    manifest = json.loads((tool / "source-kit.json").read_bytes())
    if (manifest["git_base"] != BASE or manifest["entry"] != ENTRY
            or manifest["patch_sha256"] != file_hash(tool / ("application.patch" if (tool / "application.patch").is_file() else "runtime.patch"))
            or manifest["version_sha256"] != file_hash(kit / "VERSION")):
        raise ValueError("Kit identity, version or patch changed")
    expected = manifest["source_files"] | (manifest["generated_application_inputs"] if generated else {})
    for relative, digest in expected.items():
        if file_hash(verified_path(kit, relative)) != digest:
            raise ValueError(f"Source-kit input differs: {relative}")
    for directory in ("runtime", "recomp", "tools"):
        present = {p.relative_to(kit).as_posix() for p in (kit / directory).rglob("*") if p.is_file()}
        if not generated:
            present.difference_update(manifest["generated_application_inputs"])
        if present != {p for p in expected if p.startswith(directory + "/")}:
            raise ValueError(f"Unpinned file exists under {directory}")
    entry = load_entry(kit)
    if sorted(obj for _, obj in entry["runtime_sources"]()) != manifest["normal_runtime_objects"]:
        raise ValueError("Normal translation unit selection changed")
    return manifest, entry


def replay_application(root, target, manifest, patch):
    if manifest["git_base"] != BASE or manifest["entry"] != ENTRY or file_hash(patch) != manifest["patch_sha256"]:
        raise ValueError("Unexpected application source base, entry or patch")
    archived = subprocess.check_output(["git", "archive", "--format=zip", BASE, "--", *BASE_PATHS], cwd=root)
    with ZipFile(BytesIO(archived)) as base:
        tracked = {safe_name(entry.filename): base.read(entry) for entry in base.infolist() if not entry.is_dir()}
    edits = manifest["patch_entries"]
    expected = manifest["source_files"]
    if set(tracked) | set(edits) != set(expected):
        raise ValueError("Pinned application file inventory differs from Git plus patch")
    for name, edit in edits.items():
        safe_name(name)
        original = digest_bytes(tracked[name]) if name in tracked else None
        if edit["base_sha256"] != original:
            raise ValueError(f"Wrong Git preimage for {name}")
    for name, raw in tracked.items():
        path = verified_path(target, name)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(raw)
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(target.parent))
    for mode in ("--check", "--apply"):
        subprocess.run(["git", "-c", "core.autocrlf=false", "apply", "--no-index", "--whitespace=nowarn", mode, str(patch)],
                       cwd=target, env=env, check=True)
    for name, entry in edits.items():
        path = verified_path(target, name)
        endings = entry["endings"]
        if endings:
            parts = path.read_bytes().split(b"\n")
            exceptions = set(endings["exceptions"])
            crlf = endings["mode"] == "crlf-except"
            path.write_bytes(b"\n".join(line + (b"\r" if (i in exceptions) != crlf else b"") if i < len(parts) - 1
                                       else line for i, line in enumerate(parts)))
    present = {p.relative_to(target).as_posix() for p in target.rglob("*") if p.is_file()}
    if present != set(expected) or any(file_hash(verified_path(target, name)) != expected[name] for name in present):
        raise ValueError("Recovered application source differs from the verified inventory")
    return len(present)


def repository():
    return Path(subprocess.check_output(["git", "rev-parse", "--show-toplevel"], cwd=HERE,
                                       text=True).strip()).resolve(strict=True)


def verify_cumulative_patch(kit, manifest):
    patch = kit / "build/application.patch"
    if not patch.is_file():
        raise ValueError("This kit predates the cumulative application patch")
    with TemporaryDirectory(prefix="kit-replay-", dir=HERE) as scratch:
        return replay_application(repository(), Path(scratch).resolve(), manifest, patch)


def application_scanner(kit, manifest):
    # Use the maintained checkout's content criteria, while the restored build tools retain their exact source.
    scanner = runpy.run_path(str(repository() / "tools/check_content.py"))
    for name in manifest["patch_entries"]:
        path = kit / name
        limit = scanner["LARGE_SOURCE_LIMITS"].get(name, scanner["MAX_BYTES"])
        if (scanner["problems_for"](path, max_bytes=limit) or scanner["compiled_shader"](path) or
                scanner["recorded_in_play"](path, None)):
            raise ValueError(f"Application handoff contains an unexpected source member: {name}")
    return scanner


def verify_staged_application(out):
    root = repository()
    objects = subprocess.check_output(["git", "rev-parse", "--path-format=absolute", "--git-path", "objects"],
                                      cwd=root, text=True).strip()
    paths = sorted(path.relative_to(root).as_posix() for path in out.iterdir())
    # The private index and object store keep this content check away from the user's staged changes.
    with TemporaryDirectory(prefix="application-content-", dir=root / "build") as scratch:
        temporary = Path(scratch)
        own_objects = temporary / "objects"
        own_objects.mkdir()
        env = dict(os.environ, GIT_INDEX_FILE=str(temporary / "index"), GIT_OBJECT_DIRECTORY=str(own_objects),
                   GIT_ALTERNATE_OBJECT_DIRECTORIES=objects)
        subprocess.run(["git", "read-tree", "--empty"], cwd=root, env=env, check=True)
        subprocess.run(["git", "-c", "core.autocrlf=false", "--literal-pathspecs", "add", "-f", "--", *paths],
                       cwd=root, env=env, check=True)
        subprocess.run([sys.executable, "-B", str(root / "tools/check_content.py"), "--staged"], cwd=root, env=env, check=True)


def export_application(kit, out):
    manifest, _ = verify_kit(kit)
    verify_cumulative_patch(kit, manifest)
    scanner = application_scanner(kit, manifest)
    original = (kit / "build/application.patch").read_bytes()
    start, *members = re.split(br"(?m)(?=^diff --git )", original)
    if start or not members:
        raise ValueError("Missing application source change groups")
    groups = []
    group = bytearray()
    limit = scanner["MAX_BYTES"]
    for diff in members:
        if len(diff) > limit:
            raise ValueError("A single application's file change group exceeds the source content limit")
        if len(group) + len(diff) > limit:
            groups.append(bytes(group))
            group.clear()
        group.extend(diff)
    if group:
        groups.append(bytes(group))
    assert b"".join(groups) == original
    out.mkdir()
    parts = {}
    for index, raw in enumerate(groups, 1):
        name = f"application-{index:02d}.patch"
        path = out / name
        if b"\0" in raw or scanner["problems_for"](path, data=raw):
            raise ValueError(f"Application source change group failed content checks: {name}")
        path.write_bytes(raw)
        parts[name] = digest_bytes(raw)
    save_json(out / "source-kit.json", {**manifest, "patch_parts": parts})
    shutil.copyfile(HERE / "materialize.py", out / "materialize.py")
    for path in out.iterdir():
        if scanner["problems_for"](path):
            raise ValueError(f"Application handoff file failed content checks: {path.name}")
    verify_staged_application(out)
    print(f"Exported source-only application overlay for {manifest['artifact'][:8]}")


def hydrate_application(source, out):
    root = repository()
    build = root / "build"
    if not build.is_dir():
        build.mkdir()
    if build.resolve(strict=True) != build or out.parent != build or not out.name.startswith("resource-path-source-"):
        raise ValueError("Application source must use a new resource-path-source-* leaf under this repository's build folder")
    manifest_file = source / "source-kit.json"
    manifest = json.loads(manifest_file.read_bytes())
    contents = []
    for index, (name, expected) in enumerate(manifest["patch_parts"].items(), 1):
        if name != f"application-{index:02d}.patch":
            raise ValueError("Unexpected application change group order")
        raw = verified_path(source, name).read_bytes()
        if digest_bytes(raw) != expected:
            raise ValueError(f"Application source change group differs: {name}")
        contents.append(raw)
    application = b"".join(contents)
    if digest_bytes(application) != manifest["patch_sha256"]:
        raise ValueError("Combined application source patch differs")
    out.mkdir()
    with TemporaryDirectory(prefix="application-patch-", dir=build) as scratch:
        patch = Path(scratch) / "application.patch"
        patch.write_bytes(application)
        count = replay_application(root, out, manifest, patch)
    metadata = out / "build"
    metadata.mkdir()
    (metadata / "application.patch").write_bytes(application)
    shutil.copyfile(manifest_file, metadata / manifest_file.name)
    verify_kit(out, generated=False)
    application_scanner(out, manifest)
    print(f"Recovered {count} application sources and {len(manifest['normal_runtime_objects'])} normal runtime objects")


def build_plan(entry, out):
    state = entry["load_state"](out / "build-cache/state.json")
    source = entry["BuiltSource"](out, state)
    entry["check"](source)
    if not (out / "build-cache/lift/layout.json").is_file():
        raise ValueError("Isolated workspace has no completed lift")
    return entry["steps_to_run"](state, source.identity, out, "compile")


def checked_inputs(entry, install):
    state = entry["load_state"](install / "build-cache/state.json")
    source = entry["BuiltSource"](install, state)
    entry["check"](source)
    steps = state["steps"]
    for step in ("exefs", "romfs", "lift"):
        latest = entry["step_key"](step, source.identity, install)
        if steps.get(step) != latest:
            raise ValueError(f"The maintained kit cannot adopt the installed {step} input unchanged")
    if entry["mod_digest"](install):
        raise ValueError("Installed code mods require a separately authorized lift")
    return state


def hardlink(source, out, filename):
    actual = verified_path(source, filename)
    target = verified_path(out, filename)
    if not actual.is_file():
        raise ValueError(f"Missing immutable build input {filename}")
    target.parent.mkdir(parents=True, exist_ok=True)
    os.link(actual, target)
    stat = actual.stat()
    return [stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns]


def seed_guest_objects(install, out, entry):
    source = install / "build-cache/obj"
    destination = out / "build-cache/obj"
    metadata = json.loads((source / "objects.json").read_bytes())
    cache = {}
    expected = 0
    for name, record in sorted(metadata.items()):
        if not name.startswith(GUEST_OBJECT) or not name.endswith(".o") or Path(name).name != name:
            continue
        source_obj = source / name
        if not source_obj.is_file():
            continue
        expected += source_obj.stat().st_size
        if expected > 450 * (1 << 20):
            raise ValueError("Local mutable object seed exceeds the audit cap")
        dependencies = {}
        for old, rec in record["deps"].items():
            dep = Path(old)
            if dep.is_absolute() and dep.is_relative_to(install):
                old = os.path.normcase(str(out / dep.relative_to(install)))
            dependencies[old] = rec if isinstance(rec, str) else rec[0]
        cache[name] = {"key": record["key"], "deps": dependencies}
    destination.mkdir()
    for name in cache:
        shutil.copyfile(source / name, destination / name)
    lifted = source / entry["LIFTED_BUILD"]
    if lifted.is_file():
        shutil.copyfile(lifted, destination / lifted.name)
    save_json(destination / "objects.json", cache)
    return {"objects": len(cache), "bytes": expected}


def isolated_out(path, install):
    out = path.resolve()
    if out == install or out.is_relative_to(install) or install.is_relative_to(out):
        raise ValueError("Output overlaps the installation")
    if out.drive.casefold() != install.drive.casefold() or out.parent.name.casefold() != "build" or not out.name.startswith("resource-core-normal-"):
        raise ValueError("Disposable workspace must be a resource-core-normal-* leaf in a build folder on the input volume")
    return out


def prepare(kit, install, out):
    manifest, entry = verify_kit(kit)
    state = checked_inputs(entry, install)
    if manifest.get("cached_lift"):
        for name, digest in manifest["cached_lift"]["tested_layout"].items():
            if file_hash(install / "build-cache/lift" / safe_name(name)) != digest:
                raise ValueError(f"Cached lift does not match the playable source: {name}")
    if shutil.disk_usage(out.anchor).free < 3 * GIB:
        raise ValueError("The disposable output needs 3 GiB of headroom")
    raw = ["exefs/" + name for name in entry["EXEFS_FILES"]] + ["romfs/romfs.bin", "romfs/index.json"]
    lift = install / "build-cache/lift"
    lift_paths = sorted(p.relative_to(install).as_posix() for p in lift.rglob("*") if p.is_file())
    if not lift_paths:
        raise ValueError("No reusable lift paths")
    out.mkdir(parents=True)
    links = {path: hardlink(install, out, path) for path in raw + lift_paths}
    state["steps"].pop("compile", None)
    save_json(out / "build-cache/state.json", state)
    seed = seed_guest_objects(install, out, entry)
    plan = build_plan(entry, out)
    if plan != ["compile"]:
        raise ValueError(f"Maintained entry requested unexpected work: {plan}")

    translator = kit / "build/xlate"
    translator.mkdir(exist_ok=True)
    tools = {}
    for name in (entry["XLATE_NAME"], "nx2navi_xlate.id"):
        source = verified_path(install, name)
        target = translator / name
        shutil.copyfile(source, target)
        tools[name] = file_hash(target)
    save_json(out / "build-cache/isolated-inputs.json", {
        "game_version": "1.1.1", "main_build": entry["MAIN_BUILD_ID"][:8], "source_artifact": manifest["artifact"],
        "source_receipt": file_hash(kit / "build/source-kit.json"), "preflight_steps": plan,
        "selected_translation_tool": tools, "immutable_input_links": links,
        "installation_state_sha256": file_hash(install / "build-cache/state.json"),
        "copied_guest_objects": seed,
    })
    print(f"Ready for normal compile only; {len(links)} shared read-only inputs and {seed['objects']} private cached guest objects")


def verify_links(install, out, record):
    for name, expected in record["immutable_input_links"].items():
        for root in (install, out):
            stat = verified_path(root, name).stat()
            if [stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns] != expected:
                raise ValueError(f"Immutable installed input changed: {name}")
    if file_hash(install / "build-cache/state.json") != record["installation_state_sha256"]:
        raise ValueError("Installation state changed")
    for name, expected in record["selected_translation_tool"].items():
        if file_hash(install / name) != expected:
            raise ValueError(f"Installed translation tool changed: {name}")


def archive_compiler_bytecode(kit):
    # The maintained isolated RomFS indexer imports check_content in its own Python process.
    # Keep its generated cache outside the pinned source inventory before checking the kit.
    import importlib.util
    import struct
    tag = sys.implementation.cache_tag
    file = kit / "tools/__pycache__" / f"check_content.{tag}.pyc"
    if not file.exists():
        return None
    if file.resolve(strict=True) != file or file.is_junction() or file.parent.is_junction():
        raise ValueError("Unexpected link in the private tool bytecode path")
    source = kit / "tools/check_content.py"
    manifest = json.loads((kit / "build/source-kit.json").read_bytes())
    if file_hash(source) != manifest["source_files"]["tools/check_content.py"]:
        raise ValueError("Python generated bytecode from an unverified source file")
    raw = file.read_bytes()
    if len(raw) < 16 or raw[:4] != importlib.util.MAGIC_NUMBER:
        raise ValueError("Unexpected private generated Python bytecode header")
    flags, stamp, size = struct.unpack("<III", raw[4:16])
    if flags or stamp != (int(source.stat().st_mtime) & 0xffffffff) or size != (source.stat().st_size & 0xffffffff):
        raise ValueError("Private generated bytecode has different source time or size")
    archive = kit / "build/generated-tool-bytecode"
    archive.mkdir(exist_ok=True)
    if archive.resolve(strict=True) != archive or archive.is_junction():
        raise ValueError("Unexpected link in private Python cache storage")
    identity = file_hash(file)
    target = archive / (identity[:16] + "-" + file.name)
    if target.exists() and (target.resolve(strict=True) != target or file_hash(target) != identity):
        raise ValueError("The generated Python cache location is already occupied")
    file.replace(target)
    return identity


def compile_kit(kit, install, out, msys, jobs):
    bytecode = archive_compiler_bytecode(kit)
    manifest, entry = verify_kit(kit)
    cache = out / "build-cache"
    record = json.loads((cache / "isolated-inputs.json").read_bytes())
    if (record["source_receipt"] != file_hash(kit / "build/source-kit.json") or
            record["source_artifact"] != manifest["artifact"] or build_plan(entry, out) != ["compile"]):
        raise ValueError("The original exact compile-only plan no longer matches")
    verify_links(install, out, record)
    for name, expected in record["selected_translation_tool"].items():
        if file_hash(kit / "build/xlate" / name) != expected:
            raise ValueError(f"Disposable translation tool changed: {name}")
    cmd = [sys.executable, "-B", "-I", str(kit / ENTRY), "--rebuild", "--out", str(out),
           "--msys", str(msys), "--jobs", str(jobs), "--until", "compile"]
    log = cache / "normal-build.log"
    with log.open("w", encoding="utf-8", newline="\n") as stream:
        create_flags = subprocess.BELOW_NORMAL_PRIORITY_CLASS if os.name == "nt" else 0
        print(f"Compiling through the maintained Windows entry point, {jobs} jobs", flush=True)
        env = dict(os.environ, NX2NAVI_RENDERER_CPU="generic")
        result = subprocess.run(cmd, cwd=kit, stdout=stream, stderr=subprocess.STDOUT,
                                creationflags=create_flags, env=env)
    new_bytecode = archive_compiler_bytecode(kit)
    verify_links(install, out, record)
    if result.returncode:
        raise ValueError(f"Maintained build failed ({result.returncode}); see {log}")
    raw = log.read_text(encoding="utf-8", errors="replace")
    if any(f"{name}: done before" not in raw for name in ("exefs", "romfs", "lift")) or "  linking\n" not in raw:
        raise ValueError("Build completed without the exact required compile-only link disposition")
    verify_kit(kit)
    selected = [Path(line.strip().strip('"')).name for line in (cache / "link.rsp").read_text().splitlines()]
    if {name for name in selected if name.startswith("rt_")} != set(manifest["normal_runtime_objects"]):
        raise ValueError("Normal linker omitted a pinned application source")
    exe = out / "ocarina.exe"
    save_json(cache / "normal-build.json", {"source_artifact": record["source_artifact"], "source_receipt": record["source_receipt"],
        "exe": exe.name, "sha256": file_hash(exe), "bytes": exe.stat().st_size, "job_count": jobs, "linked_objects": len(selected),
        "preflight_steps": ["compile"], "log_sha256": file_hash(log), "preserved_install_inputs": True,
        "generated_tool_bytecode": sorted({digest for digest in (bytecode, new_bytecode) if digest})})
    print(f"Normal 1.1.1 compile/link verified: {exe.stat().st_size} bytes")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="mode", required=True)
    make = modes.add_parser("stage")
    make.add_argument("stage", type=Path)
    make.add_argument("expected")
    make.add_argument("name")
    make.add_argument("--cached-lift", type=Path, metavar="INSTALL_ROOT",
                      help="adopt the Git-pinned lifter patch after verifying INSTALL_ROOT/build-cache/lift")
    export = modes.add_parser("export-application")
    export.add_argument("kit", type=Path)
    export.add_argument("output", type=Path)
    hydrate = modes.add_parser("hydrate")
    hydrate.add_argument("output", type=Path)
    for mode in ("verify", "prepare", "compile"):
        p = modes.add_parser(mode)
        p.add_argument("kit", type=Path)
        if mode == "verify":
            p.add_argument("--replay", action="store_true", help="independently reconstruct all app sources from Git and the cumulative patch")
        else:
            p.add_argument("--install", type=Path, required=True)
            p.add_argument("--out", type=Path, required=True)
        if mode == "compile":
            p.add_argument("--msys", type=Path, required=True)
            p.add_argument("--jobs", type=int, choices=range(1, 9), default=2)
    args = parser.parse_args()
    if args.mode == "export-application":
        export_application(args.kit.resolve(strict=True), args.output.resolve())
        return
    if args.mode == "hydrate":
        hydrate_application(HERE, args.output.resolve())
        return
    if args.mode == "stage":
        make_kit(args.stage.resolve(), args.expected, args.name, args.cached_lift.resolve() if args.cached_lift else None)
        return
    kit = args.kit.resolve()
    if kit.parent != HERE or not kit.name.startswith("kit-"):
        parser.error("Expected an isolated kit-* leaf of the private build audit")
    if args.mode == "verify":
        proof, _ = verify_kit(kit)
        if args.replay:
            count = verify_cumulative_patch(kit, proof)
            print(f"Reconstructed {count} application sources for {proof['artifact']}")
        else:
            print(f"Verified source kit for {proof['artifact']}")
        return
    install = args.install.resolve()
    out = isolated_out(args.out, install)
    if args.mode == "prepare":
        prepare(kit, install, out)
    else:
        compile_kit(kit, install, out, args.msys.resolve(), args.jobs)


if __name__ == "__main__":
    main()
