"""Link the shadow finite-handle measurement against the verified WIP 16 build."""

from concurrent.futures import ThreadPoolExecutor
import ctypes
from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
ROOT = MATCH.parents[1]
PROJECT_BUILD = ROOT / ".worktrees/resource-path/build"
BASE = MATCH / "draw-reuse"
PARENT = "283c3bce1f9f28196963c4c8ee2e5538359501816011fac4c824ad785cf79f0e"
MANIFESTS = {
    "flags": (PROJECT_BUILD / "resource-core-hybrid-player-fourfold-production/input-manifest.json",
              "3fae392c41c094299f4ae43ff845f990e83086645fb884830054311c43d53d8a"),
    "partial": (PROJECT_BUILD / "resource-core-hybrid-player-partial-prefix/input-manifest.json",
                "3cb307db45f1d8fc2a1d917254419b90f52fa94b2c210bdf2145c814afdb89de"),
    "writer-growth": (MATCH / "writer-growth/candidate.json", "b4db20fd4ce68245b8f9b329b278351856a3ae7e5a7884aae752425a56290e04"),
    "replay-suite": (MATCH / "replay-suite/build.json", "9b111097ba21528c3ab21e0ffc55bfb89fd349ba1ee9f3730f1aa1f83a35c276"),
    "texture-reuse": (MATCH / "texture-reuse/build.json", "0f7e1e5cfa878ee9d5059f37b18a4d6ba1b3cfef27fb15160653d61aeac92490"),
    "address-index": (MATCH / "address-index/build.json", "06f42c0a7cdb1c2acf4fd96a19009791b294751b284cd4630a7cfa174a8c2bb1"),
    "draw-reuse": (BASE / "build.json", "5e10b697554278d34fa30827bf38360155077969de2c3a4bdf4b2eb6ae08f730"),
    "parent-overlay": (BASE / "objects/overlay.json", "46ef5c14357ca9e00d126b1b14fcd9684df7b167f7880e2b7613e1ba5e899bd9"),
}
RESPONSE = BASE / "objects/link.rsp"
RESPONSE_HASH = "356ed3e3cb16b7a84b7bad0da08fdf4c4b2b9eafca2cf1ffa38f2827bc92ae9b"
REPLACED = ("vk_exec_draw.c", "perf.c")
ADDED = ("finite_handle_eval.c", "finite_handle_table.c")
HEADERS = ("finite_handle_eval.h", "vk_finite_handle_shadow.inc", "vk_finite_handle_source.inc")


def digest(path):
    with Path(path).open("rb") as file:
        return file_digest(file, "sha256").hexdigest()


def need(ok, message):
    if not ok:
        raise RuntimeError(message)


def pinned(path, wanted):
    actual = digest(path)
    need(actual == wanted, f"Digest changed for {path}: {actual}")


def save_json(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def data_inputs():
    manifests = {}
    for name, (path, sha256) in MANIFESTS.items():
        pinned(path, sha256)
        manifests[name] = json.loads(path.read_bytes())
    need(manifests["draw-reuse"]["sha256"] == PARENT, "Incorrect parent receipt")
    pinned(BASE / "ocarina-draw-reuse.exe", PARENT)
    pinned(RESPONSE, RESPONSE_HASH)
    for name, sha256 in manifests["flags"]["toolchain"].items():
        pinned(Path(name), sha256)
    for name, sha256 in manifests["flags"]["additional_link_inputs"].items():
        pinned(Path(name), sha256)
    return manifests


def overlay_inputs(manifests, original, dest):
    expected = dict(manifests["partial"]["effective_source_inputs"])
    expected["runtime/resource_core_registry.c"] = manifests["writer-growth"]["registry_source_new_sha256"]
    for lane in ("replay-suite", "texture-reuse", "address-index", "draw-reuse"):
        expected.update(manifests[lane]["sources"])
    overlay = manifests["parent-overlay"]
    entries = {entry["name"]: entry for entry in overlay["roots"]}
    need(len(entries) == len(overlay["roots"]), "Duplicate inherited overlay path")
    for name, entry in entries.items():
        relative = Path(name).relative_to(original).as_posix()
        pinned(Path(entry["external-contents"]), expected[relative])
    changes = {}
    for file in (*REPLACED, *ADDED, *HEADERS):
        relative = "runtime/" + file
        path = HERE / "source" / relative
        name = (original / relative).as_posix()
        need((file in REPLACED) == (name in entries), f"Unexpected inherited overlay entry {relative}")
        entries[name] = {"type": "file", "name": name, "external-contents": path.as_posix()}
        changes[relative] = digest(path)
    overlay["roots"] = list(entries.values())
    save_json(dest / "overlay.json", overlay)
    return changes


def link(flags, env, response, output):
    args = [arg for arg in flags if not arg.startswith("-Wl,-Map,") and arg != "-Wl,--trace"]
    args[args.index("-o") + 1] = str(output)
    args[next(i for i, arg in enumerate(args) if arg.startswith("@"))] = "@" + str(response)
    subprocess.run(args, env=env, check=True)


def compile_objects(manifests, original, dest, env):
    vfs = dest / "overlay.json"
    compile_flags = manifests["partial"]["compile"] | manifests["flags"]["compile"]

    def compile_unit(unit):
        args = list(compile_flags.get(unit, compile_flags["vk_exec.c"]))
        obj = dest / ("rt_" + Path(unit).stem + ".o")
        dependencies = obj.with_suffix(".d")
        # The driver checks that a translation-unit path exists before the frontend opens the VFS.
        source_dir = (HERE / "source" if unit in ADDED else original) / "runtime"
        args[-1] = str(source_dir / unit)
        for flag, path in (("-o", obj), ("-MF", dependencies), ("-ivfsoverlay", vfs)):
            args[args.index(flag) + 1] = str(path)
        subprocess.run(args, env=env, check=True)
        found = dependencies.read_text().replace("\\ ", " ").replace("\\", "/")
        includes = HEADERS if unit == "vk_exec_draw.c" else ("finite_handle_eval.h",) if unit in ADDED else ()
        for source in (unit, *includes):
            need((source_dir / source).as_posix() in found, f"Missing compile dependency {unit}: {source}")
        return unit, obj

    with ThreadPoolExecutor(max_workers=3) as pool:
        return dict(pool.map(compile_unit, (*REPLACED, *ADDED)))


def imports(exe, objdump, env):
    output = subprocess.check_output([str(objdump), "-p", str(exe)], env=env, text=True)
    need("file format pei-x86-64" in output, f"Incorrect executable format: {exe}")
    return sorted(name.lower() for name in re.findall(r"DLL Name:\s+(\S+)", output))


def symbols(exe, nm, env):
    wanted = {"fh_evaluate", "fh_find_recipe", "fh_field_recipe_count", "fh_field_recipes", "vk_finite_handle_shadow_write"}
    found = {}
    with subprocess.Popen([str(nm), "--defined-only", str(exe)], env=env, text=True, stdout=subprocess.PIPE) as process:
        for line in process.stdout:
            fields = line.split()
            if len(fields) == 3 and fields[-1] in wanted:
                found[fields[-1]] = fields[-2]
        need(process.wait() == 0, f"Cannot inspect linked symbols: {exe}")
    need(set(found) == wanted and found["vk_finite_handle_shadow_write"] == "T", f"Shadow link symbols: {found}")
    return found


def verify_close_hook(exe, objdump, env):
    output = subprocess.check_output([str(objdump), "--disassemble=perf_summary_flush", str(exe)], env=env, text=True)
    need(re.search(r"\bcall\s+\w+\s+<vk_finite_handle_shadow_write>", output),
         "The linked close path does not call the shadow writer")


def build():
    # Child compiler processes inherit this mode if a required DLL is absent.
    ctypes.windll.kernel32.SetErrorMode(0x0001 | 0x0002 | 0x8000)
    manifests = data_inputs()
    flags = manifests["flags"]
    original = Path(flags["compile"]["vk_exec_draw.c"][-1]).parents[1]
    clang = Path(flags["compile"]["vk_exec_draw.c"][0])
    dest = HERE / "objects"
    dest.mkdir(exist_ok=True)
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"],
           "TEMP": str(dest), "TMP": str(dest)}
    changes = overlay_inputs(manifests, original, dest)
    inherited = [Path(line.strip('"')) for line in RESPONSE.read_text().splitlines()]
    need(len(inherited) == 736 and len(set(inherited)) == 736, "Unexpected inherited object count")
    with ThreadPoolExecutor(max_workers=4) as pool:
        parent_hashes = dict(zip(map(str, inherited), pool.map(digest, inherited), strict=True))
    save_json(dest / "parent-objects.json", parent_hashes)
    with tempfile.TemporaryDirectory(prefix="parent-link-", dir=dest) as folder:
        # GNU ld records the original output basename in the PE export directory.
        control = Path(folder) / "link-output.exe"
        link(flags["link"], env, RESPONSE, control)
        pinned(control, PARENT)
    print("Verified byte-identical WIP 16 link from 736 inherited objects.", flush=True)

    compiled = compile_objects(manifests, original, dest, env)
    objects = list(inherited)
    for unit in REPLACED:
        obj = compiled[unit]
        (index,) = (i for i, parent in enumerate(inherited) if parent.name == obj.name)
        objects[index] = obj
    objects.extend(compiled[unit] for unit in ADDED)
    response = dest / "link.rsp"
    response.write_text("\n".join(f'"{path.as_posix()}"' for path in objects) + "\n", encoding="utf-8")
    exe = HERE / "ocarina-finite-handles.exe"
    pending = dest / "finite-link-output.exe"
    link(flags["link"], env, response, pending)
    objdump = clang.with_name("objdump.exe")
    dependencies = imports(pending, objdump, env)
    need(dependencies == imports(BASE / "ocarina-draw-reuse.exe", objdump, env), "Executable imports changed")
    linked_symbols = symbols(pending, clang.with_name("nm.exe"), env)
    verify_close_hook(pending, objdump, env)
    flag = b"NX2NAVI_FINITE_HANDLES_SHADOW\0"
    need(flag in compiled["vk_exec_draw.c"].read_bytes(), "Opt-in shadow flag not present in compiled renderer")
    for path, sha256 in parent_hashes.items():
        pinned(Path(path), sha256)
    for path, sha256 in changes.items():
        pinned(HERE / "source" / path, sha256)

    os.replace(pending, exe)
    target = MATCH / "2nx2navi" / exe.name
    with tempfile.TemporaryDirectory(prefix="finite-stage-", dir=dest) as folder:
        staging = Path(folder) / exe.name
        os.link(exe, staging)
        os.replace(staging, target)
    need(os.path.samefile(exe, target), "Staged binary is not a hard link")
    sha256 = digest(exe)
    pinned(target, sha256)
    receipt = dict(version=(HERE / "VERSION").read_text().strip(), parent=PARENT, sha256=sha256,
                   parent_link_reproduced=True, parent_objects_count=len(inherited), unchanged_objects=len(inherited)-len(REPLACED),
                   parent_objects_manifest_sha256=digest(dest / "parent-objects.json"), response_sha256=digest(response),
                   manifest_pins={name: expected for name, (_, expected) in MANIFESTS.items()},
                   parent_response_sha256=RESPONSE_HASH, inherited_overlay_count=len(manifests["parent-overlay"]["roots"])-len(ADDED)-len(HEADERS),
                   sources=changes, units=list(compiled), objects={unit: digest(obj) for unit, obj in compiled.items()},
                   linked_symbols=linked_symbols, imports=dependencies, opt_in_flag=flag[:-1].decode(),
                   linked_close_hook=True,
                   staged_path=str(target), staged_hard_link=True, game_run=False)
    save_json(HERE / "build.json", receipt)
    print(receipt["version"], sha256, flush=True)


if __name__ == "__main__":
    build()
