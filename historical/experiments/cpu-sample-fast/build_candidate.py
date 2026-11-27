"""Build the retained CPU image path over the exact WIP28 diagnostic image."""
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
BASE = MATCH / "binding-shadow"
PREV = runpy.run_path(str(BASE / "build_candidate.py"))
need, pinned, digest, link, imports, save, affected_units = (PREV[n] for n in
    ("need", "pinned", "digest", "link", "imports", "save", "affected_units"))
PARENT = "6ac3fb78af75d0b8d01bc762aebff341eec9522b7840d70b9104142a2373d752"
RECEIPT = "db629222cbd5695ef11e2cbcdbfae94499e6b46eea606f8ed75973d6a04c1aad"
SOURCES = {
    HERE: {
        "vk_cpu_sample_draw.inc": "7b6808175888f44b8f10aed13c1eb9a1bdf8c4c6ee40c72dfec7f5e41cb61fe6",
        "vk_cpu_sample_phase.inc": "ba2058e7f5c4e65303cbb941106b8ced980f6d516dc37e3c3f5e2f34d767be42",
        "vk_cpu_sample_source.inc": "c5a89477d8f529353ef4a4e0e35159c3dcdb01e39a84f61093912a2e7150ca69",
        "vk_cpu_sample.h": "6e702433a3be078b9b86f3643fe718deb2b2c7966a8b6a821f032b7639c6343d",
        "vk_memory.c": "8e2a6df7bc72283d1bbc2cea5dc671670622927b69478353fff11f7ae1486e0f",
    },
    MATCH / "named-proof-history": {
        "texture_address_history.h": "3941300f2e791363c5b8a56dc59e74cbb93dc94872caf9181094f77972916f2c",
        "texture_address_history.inc": "8b57c17cdf43a246b9add73a307e66bc58082354f966b75b839dc6e5e2efb934",
        "texture_mapping_observe.inc": "e46b0c437f4defc4411fc08b5847e3a77d46031765a59abafd23795ccb20f384",
        "texture_table_draw.inc": "5ec41900292e6f308b99c5133b7133ce9ca7503f93e0e506a43dd1133a30faa3",
        "texture_table_sample.inc": "9ba50acb68ba0283df628f28a64bdd50e67f6a72e4c89ab68145172f4afca9ae",
        "texture_table_watch.h": "1bdf6fb9297813aca4b2269c0b03e4d0d18b3c850c443023085b037355a37d7b",
        "vk_texture.c": "5d8ac0cefdcaafd60f60d52d75b956d20793c15dbdbecdfa6c9bd9cfbdd3fac8",
    },
}


def build(syntax_only):
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    wip27 = PREV["PREV"]
    wip26 = wip27["PREV"]
    wip25 = wip26["PREV"]
    old_parent, manifests, original, expected, _, _, _, old_objects = wip25["PREV"]["inputs"]()
    replacement = {}
    previous = old_parent["sha256"]
    for folder, binary_sha, receipt_sha in (
            (wip25["BASE"], wip25["PARENT"], wip25["RECEIPT"]),
            (wip26["BASE"], wip26["PARENT"], wip26["RECEIPT"]),
            (wip27["BASE"], wip27["PARENT"], wip27["RECEIPT"]),
            (PREV["BASE"], PREV["PARENT"], PREV["RECEIPT"]),
            (BASE, PARENT, RECEIPT)):
        pinned(folder / "build.json", receipt_sha)
        parent = json.loads((folder / "build.json").read_bytes())
        need((parent["sha256"], parent["parent"]) == (binary_sha, previous), "Wrong lineage")
        previous = binary_sha
        expected.update(parent["sources"])
        replacement.update({"rt_" + Path(name).stem + ".o": (folder, sha)
                            for name, sha in parent["objects"].items()})
    pinned(BASE / "ocarina-binding-shadow.exe", PARENT)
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
    need(set(units) == {"runtime/vk_bind_recipe.c", "runtime/vk_exec_draw.c", "runtime/vk_memory.c", "runtime/vk_texture.c"},
         "Unexpected translation units " + str(units))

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
            check = Path(temp) / "ocarina-binding-shadow-link-output.exe"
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
        print("Retained CPU image source overlay passes pinned production syntax", flush=True)
        return
    need(observed_deps == set(changes), "Missing changed source dependency")
    response = out / "link.rsp"
    response.write_text("\n".join(f'"{p.as_posix()}"' for p in objects) + "\n")
    pending = out / "ocarina-cpu-sample-fast-link-output.exe"
    link(flags, env, response, pending)
    dependencies = imports(pending, clang.with_name("objdump.exe"), env)
    need(dependencies == parent["imports"], "Import difference")
    for name, sha in changes.items():
        pinned(paths[name], sha)
    exe = HERE / "ocarina-cpu-sample-fast.exe"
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
