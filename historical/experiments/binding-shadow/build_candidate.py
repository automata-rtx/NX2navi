"""Build the optional binding receipt over the precise WIP27 production image."""
import argparse
import ctypes
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
BASE = MATCH / "resource-lookup"
PREV = runpy.run_path(str(BASE / "build_candidate.py"))
need, pinned, digest, link, imports, save, affected_units = (PREV[n] for n in
    ("need", "pinned", "digest", "link", "imports", "save", "affected_units"))
PARENT = "7d0295a4a3ac897f03dec25c4daccf2f1680990ba65638b725656a6b57b4d324"
RECEIPT = "c32f46f8af06c61ce8c26c9f49e340cb3220651eaa7f9639731c3d84170f6b97"
SOURCES = {
    HERE: {
        "vk_bind_prepared.h": "9fb8ff10fa58453549fe117c0a95f2ea2cb65a3284afb50ce1e461592edbc151",
        "vk_binding_shadow_draw.inc": "0b380a2389d671a3d09bdfe9dacaf7c3fc1bd3a4a1060c5e8fc2ec91f53f6dd6",
        "vk_binding_shadow_model.h": "b730992a8a32a762c1763e037a70e71b13d1ba366bf69e1bffa99f4be16c9310",
        "vk_exec_draw.c": "59abd0a30359a2945791bddc815c61e9e827b7a06dfdeb7ff26433b3a26391d8",
        "vk_regular_buffer_draw.inc": "f6fe856863f8f22cd5efc71b434fe4344ffb1648907b8680b01dc2b24de7a52e",
    },
    MATCH / "named-address-proof": {
        "texture_table_draw.inc": "8d61b0ef8131b0a7d7ad3e592776ad44cb95777b93ec35cc4aebc8a169c5768d",
        "texture_table_groups.inc": "74525213a7173233feb78b4de6632a31cb2b7201f64353b2f134cf5607612392",
        "texture_table_sample.inc": "22fa35fac99acf1c769a5194254bf1360c980f4b3001ead1a9710b14053b7288",
    },
}


def build(syntax_only):
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    wip26 = PREV["PREV"]
    wip25 = wip26["PREV"]
    old_parent, manifests, original, expected, _, _, _, old_objects = wip25["PREV"]["inputs"]()
    replacement = {}
    previous = old_parent["sha256"]
    for folder, binary_sha, receipt_sha in (
            (wip25["BASE"], wip25["PARENT"], wip25["RECEIPT"]),
            (wip26["BASE"], wip26["PARENT"], wip26["RECEIPT"]),
            (PREV["BASE"], PREV["PARENT"], PREV["RECEIPT"]),
            (BASE, PARENT, RECEIPT)):
        pinned(folder / "build.json", receipt_sha)
        parent = json.loads((folder / "build.json").read_bytes())
        need((parent["sha256"], parent["parent"]) == (binary_sha, previous), "Wrong lineage")
        previous = binary_sha
        expected.update(parent["sources"])
        replacement.update({"rt_" + Path(name).stem + ".o": (folder, sha)
                            for name, sha in parent["objects"].items()})
    pinned(BASE / "ocarina-resource-lookup.exe", PARENT)
    parent_response = BASE / "objects/link.rsp"
    parent_vfs = BASE / "objects/overlay.json"
    pinned(parent_response, parent["response_sha256"])
    pinned(parent_vfs, parent["overlay_sha256"])
    objects = [Path(line.strip('"')) for line in parent_response.read_text().splitlines()]
    need(len(objects) == len(set(objects)) == 736, "Wrong object inventory")
    for old, obj in zip(old_objects, objects, strict=True):
        if obj.name in replacement:
            folder, sha = replacement[obj.name]
            need(obj == folder / "objects" / old.name and obj.name == old.name, "Unexpected replacement")
            pinned(obj, sha)
        else:
            need(obj == old, "Unexpected inherited object")

    overlay = json.loads(parent_vfs.read_bytes())
    rows = {row["name"]: row for row in overlay["roots"]}
    paths = {Path(name).relative_to(original).as_posix(): Path(row["external-contents"]) for name, row in rows.items()}
    for name, path in paths.items():
        pinned(path, expected[name])
    changes = {}
    for directory, files in SOURCES.items():
        for basename, sha in files.items():
            name = "runtime/" + basename
            path = directory / "source" / name
            pinned(path, sha)
            need(name not in changes and expected.get(name) != sha, "Unchanged or duplicate override " + name)
            changes[name] = sha
            paths[name] = path
            virtual = (original / name).as_posix()
            rows[virtual] = {"type": "file", "name": virtual, "external-contents": path.as_posix()}
    units = affected_units(paths, changes, objects)
    need(set(units) == {"runtime/vk_exec_draw.c", "runtime/vk_texture.c"}, "Unexpected translation units")

    out = HERE / "objects"
    out.mkdir(exist_ok=True)
    vfs = out / "overlay.json"
    save(vfs, dict(overlay, roots=list(rows.values())))
    commands = manifests["partial"]["compile"] | manifests["flags"]["compile"]
    clang = Path(commands["vk_exec_draw.c"][0])
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"], TEMP=str(out), TMP=str(out))
    flags = manifests["flags"]["link"]
    if not syntax_only:
        with tempfile.TemporaryDirectory(dir=out) as temp:
            check = Path(temp) / "ocarina-resource-lookup-link-output.exe"
            link(flags, env, parent_response, check)
            pinned(check, PARENT)
    observed_deps, built = set(), {}
    for unit in units:
        basename = Path(unit).name
        args = list(commands.get(basename, commands["vk_exec.c"]))
        obj = out / ("rt_" + Path(unit).stem + ".o")
        dep = obj.with_suffix(".d")
        args[-1] = str(original / unit)
        for flag, value in (("-o", obj), ("-MF", dep), ("-ivfsoverlay", vfs)):
            args[args.index(flag) + 1] = str(value)
        if syntax_only:
            for flag in ("-o", "-MF", "-MT"):
                if flag in args:
                    ix = args.index(flag)
                    del args[ix:ix + 2]
            args = [arg for arg in args if arg not in ("-MMD", "-MD", "-MP", "-c")]
        subprocess.run([*args, "-fsyntax-only"] if syntax_only else args, env=env, check=True)
        if syntax_only:
            continue
        deps = dep.read_text().replace("\\ ", " ").replace("\\", "/")
        observed_deps.update(name for name in changes if (original / name).as_posix() in deps)
        index, = (i for i, path in enumerate(objects) if path.name == obj.name)
        objects[index] = obj
        built[basename] = digest(obj)
    if syntax_only:
        print("Binding shadow WIP27 source overlay passes production syntax", flush=True)
        return
    need(observed_deps == set(changes), "Missing changed source dependency")
    response = out / "link.rsp"
    response.write_text("\n".join(f'"{p.as_posix()}"' for p in objects) + "\n")
    pending = out / "ocarina-binding-shadow-link-output.exe"
    link(flags, env, response, pending)
    dependencies = imports(pending, clang.with_name("objdump.exe"), env)
    need(dependencies == parent["imports"], "Import difference")
    for name, sha in changes.items():
        pinned(paths[name], sha)
    exe = HERE / "ocarina-binding-shadow.exe"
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
         unchanged_objects=len(objects) - len(built), sources=changes, units=list(built),
         objects=built, imports=dependencies, overlay_sha256=digest(vfs),
         response_sha256=digest(response), staged_path=str(staged), staged_hard_link=True, game_run=False))
    print("Staged", sha, "from", len(built), "rebuilt units", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--syntax-only", action="store_true")
    build(parser.parse_args().syntax_only)
