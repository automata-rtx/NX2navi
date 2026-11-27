"""Build the ordinary material row receipt over the pinned WIP29 diagnostic."""
import ctypes
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
BASE = MATCH / "cpu-sample-fast"
PREV = runpy.run_path(str(BASE / "build_candidate.py"))
need, pinned, digest, link, imports, save, affected_units = (PREV[n] for n in
    ("need", "pinned", "digest", "link", "imports", "save", "affected_units"))
PARENT = "90360100fda2f520e4be969e7ff18a1eb947a3be7803121d064b48b2b5aa7214"
RECEIPT = "f435732191debe65857276a5a5de3750168d4b5185bdf9ada93e208f9bca14be"
NAMES = ("texture_table_draw.inc", "texture_table_ordinary_consumer.inc",
         "texture_table_ordinary_receipt.inc", "texture_table_sample.inc", "vk_texture_table.h")


def build():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    ancestor = PREV
    for _ in range(5):
        ancestor = ancestor["PREV"]
    _, manifests, original, _, _, _, _, _ = ancestor["inputs"]()
    pinned(BASE / "build.json", RECEIPT)
    parent = json.loads((BASE / "build.json").read_bytes())
    need(parent["sha256"] == PARENT and parent["version"] == "Beta 1 - WIP 29", "Wrong parent")
    pinned(BASE / "ocarina-cpu-sample-fast.exe", PARENT)
    parent_vfs, parent_response = (BASE / "objects" / name for name in ("overlay.json", "link.rsp"))
    pinned(parent_vfs, parent["overlay_sha256"])
    pinned(parent_response, parent["response_sha256"])
    overlay = json.loads(parent_vfs.read_bytes())
    rows = {row["name"]: row for row in overlay["roots"]}
    paths = {Path(name).relative_to(original).as_posix(): Path(row["external-contents"]) for name, row in rows.items()}
    for name, sha in parent["sources"].items():
        pinned(paths[name], sha)
    objects = [Path(line.strip('"')) for line in parent_response.read_text().splitlines()]
    need(len(objects) == len(set(objects)) == parent["parent_objects_count"] == 736, "Wrong object inventory")
    for name, sha in parent["objects"].items():
        obj, = (p for p in objects if p.name == "rt_" + Path(name).stem + ".o")
        pinned(obj, sha)

    changes = {}
    for basename in NAMES:
        name = "runtime/" + basename
        path = HERE / "source" / name
        changes[name] = digest(path)
        paths[name] = path
        virtual = (original / name).as_posix()
        rows[virtual] = {"type": "file", "name": virtual, "external-contents": path.as_posix()}
    units = affected_units(paths, changes, objects)
    need(set(units) == {"runtime/vk_exec_draw.c", "runtime/vk_texture.c"}, "Unexpected translation units " + str(units))

    out = HERE / "objects"
    out.mkdir(exist_ok=True)
    vfs = out / "overlay.json"
    save(vfs, dict(overlay, roots=list(rows.values())))
    commands = manifests["partial"]["compile"] | manifests["flags"]["compile"]
    clang = Path(commands["vk_exec_draw.c"][0])
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"], TEMP=str(out), TMP=str(out))
    flags = manifests["flags"]["link"]
    with tempfile.TemporaryDirectory(dir=out) as temp:
        check = Path(temp) / "ocarina-cpu-sample-fast-link-output.exe"
        link(flags, env, parent_response, check)
        pinned(check, PARENT)
    observed_deps, built = set(), {}
    for unit in units:
        basename = Path(unit).name
        args = list(commands[basename])
        obj = out / ("rt_" + Path(unit).stem + ".o")
        dep = obj.with_suffix(".d")
        args[-1] = str(original / unit)
        for flag, value in (("-o", obj), ("-MF", dep), ("-ivfsoverlay", vfs)):
            args[args.index(flag) + 1] = str(value)
        subprocess.run(args, env=env, check=True)
        deps = dep.read_text().replace("\\ ", " ").replace("\\", "/")
        observed_deps.update(name for name in changes if (original / name).as_posix() in deps)
        index, = (i for i, path in enumerate(objects) if path.name == obj.name)
        objects[index] = obj
        built[basename] = digest(obj)
    need(observed_deps == set(changes), "Missing changed source dependency")
    syms = subprocess.check_output([clang.with_name("nm.exe"), out / "rt_vk_exec_draw.o"], env=env, text=True)
    need(" U vk_texture_table_ordinary_read_locked" in syms, "Missing ordinary material route")
    response = out / "link.rsp"
    response.write_text("\n".join(f'"{p.as_posix()}"' for p in objects) + "\n")
    pending = out / "ocarina-ordinary-material-root-link-output.exe"
    link(flags, env, response, pending)
    dependencies = imports(pending, clang.with_name("objdump.exe"), env)
    need(dependencies == parent["imports"], "Import difference")
    for name, sha in changes.items():
        pinned(paths[name], sha)
    exe = HERE / "ocarina-ordinary-material-root.exe"
    os.replace(pending, exe)
    staged = MATCH / "2nx2navi" / exe.name
    with tempfile.TemporaryDirectory(dir=out) as temp:
        temp_link = Path(temp) / exe.name
        os.link(exe, temp_link)
        os.replace(temp_link, staged)
    need(exe.samefile(staged), "Staging failed")
    sha = digest(staged)
    save(HERE / "build.json", dict(version=(HERE / "VERSION").read_text().strip(), parent=PARENT, sha256=sha,
         parent_receipt_sha256=RECEIPT, parent_link_reproduced=True, parent_objects_count=len(objects),
         unchanged_objects=len(objects) - len(built), sources=changes, units=list(built), objects=built,
         imports=dependencies, overlay_sha256=digest(vfs), response_sha256=digest(response),
         staged_path=str(staged), staged_hard_link=True, game_run=False))
    print("Staged", sha, "from", len(built), "rebuilt units", flush=True)


if __name__ == "__main__":
    build()
