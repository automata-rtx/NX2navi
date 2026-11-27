"""Build the bounded original-submit fixture over verified WIP27."""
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
LANES = {
    "submission-fixture": {
        "nvn_api_core.c": "564632bbc88d8af5c62c050f93bc096254124283cc04e0657bc2bce7fb940455",
        "submission_fixture.h": "3ade9e7839c3ec3331a858406157f6ee2475d5f1a24bf063ccb08cad9383745f",
        "submission_fixture.inc": "8e66159458c758019019438d886257a71d417d9db502fb8eebfc6f5155cfb74c",
        "submission_fixture_digest.inc": "a08fec4b5e53d6e27d71946aaef14f788263c9b6b76c3d28c684fbbf7fb25674",
        "vk_usnap.c": "a3fd35922dce7abc0d130b1d15150393750121d43013603220ba3759c8f3485f",
    },
    "submission-output": {
        "vk_exec.c": "3a2b03b89f56c5aa034613c8adcdd78c00183c9a470dfaa9e3f17456de306830",
        "vk_exec_draw.c": "857caddf1649ef4e470ea0532e1a7e68f18e53537f1731e8e813ab2f473e6a8d",
        "submission_output.h": "8b2551198f3dce91acca03fdb1ef0f0df5a2fa0cd64078fd5e7e10d1f7c3b5bc",
        "submission_output.inc": "df847ac4c4aa3abbe1b68b59641f8056efd70bcbfb65f2b24eb84520d0b7a22a",
    },
}
UNITS = {"nvn_api_core.c", "vk_exec.c", "vk_exec_draw.c", "vk_usnap.c"}
SYMBOLS = {
    "nvn_api_core.c": " U submission_fixture_output_end",
    "vk_exec.c": " U submission_output_scene",
    "vk_exec_draw.c": " T submission_fixture_output_end",
    "vk_usnap.c": " U submission_fixture_span",
}


def build(config=None):
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    phase = globals() if config is None else config
    here, base, parent_sha, parent_receipt, lanes, wanted, symbols = (phase[key] for key in
        ("HERE", "BASE", "PARENT", "RECEIPT", "LANES", "UNITS", "SYMBOLS"))
    lineage = []
    while "inputs" not in phase:
        lineage.append(phase)
        phase = phase["PREV"]
    old, manifests, original, inherited, _, _, _, old_objects = phase["inputs"]()
    previous = old["sha256"]
    replacements = {}
    for phase in reversed(lineage):
        folder, sha, receipt = (phase[key] for key in ("BASE", "PARENT", "RECEIPT"))
        pinned(folder / "build.json", receipt)
        parent = json.loads((folder / "build.json").read_bytes())
        need((parent["parent"], parent["sha256"]) == (previous, sha), "Wrong parent chain")
        inherited.update(parent["sources"])
        replacements.update({"rt_" + Path(name).stem + ".o": (folder, expected)
                             for name, expected in parent["objects"].items()})
        previous = sha
    parent_exe = f"ocarina-{base.name}.exe"
    exe_name = f"ocarina-{here.name}.exe"
    pinned(base / parent_exe, parent_sha)
    parent_vfs, parent_rsp = (base / "objects" / name for name in ("overlay.json", "link.rsp"))
    pinned(parent_vfs, parent["overlay_sha256"])
    pinned(parent_rsp, parent["response_sha256"])
    objects = [Path(line.strip('"')) for line in parent_rsp.read_text().splitlines()]
    need(len(objects) == len(set(objects)) == len(old_objects) == 736, "Wrong object inventory")
    for old_object, obj in zip(old_objects, objects, strict=True):
        if obj.name in replacements:
            folder, expected = replacements[obj.name]
            need(obj == folder / "objects" / old_object.name, "Wrong replacement object")
            pinned(obj, expected)
        else:
            need(obj == old_object, "Wrong inherited object")

    overlay = json.loads(parent_vfs.read_bytes())
    rows = {row["name"]: row for row in overlay["roots"]}
    paths = {Path(name).relative_to(original).as_posix(): Path(row["external-contents"]) for name, row in rows.items()}
    for name, path in paths.items():
        pinned(path, inherited[name])
    changes = {}
    for lane, sources in lanes.items():
        for basename, sha in sources.items():
            name = "runtime/" + basename
            need(name not in changes and inherited.get(name) != sha, "Unchanged or non-unique override " + name)
            path = MATCH / lane / "source" / name
            pinned(path, sha)
            changes[name], paths[name] = sha, path
            virtual = (original / name).as_posix()
            rows[virtual] = {"type": "file", "name": virtual, "external-contents": path.as_posix()}
    units = affected_units(paths, changes, objects)
    need(set(units) == {"runtime/" + name for name in wanted}, "Unexpected rebuilt units " + str(units))

    out = here / "objects"
    out.mkdir(exist_ok=True)
    vfs = out / "overlay.json"
    save(vfs, dict(overlay, roots=list(rows.values())))
    commands = manifests["partial"]["compile"] | manifests["flags"]["compile"]
    clang = Path(commands["vk_exec.c"][0])
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"], TEMP=str(out), TMP=str(out))
    flags = manifests["flags"]["link"]
    with tempfile.TemporaryDirectory(dir=out) as temp:
        check = Path(temp) / (Path(parent_exe).stem + "-link-output.exe")
        link(flags, env, parent_rsp, check)
        pinned(check, parent_sha)
    observed_deps, built = set(), {}
    for unit in units:
        basename = Path(unit).name
        args = list(commands.get(basename, commands["vk_exec.c"]))
        obj = out / ("rt_" + Path(unit).stem + ".o")
        dep = obj.with_suffix(".d")
        args[-1] = str(original / unit)
        for flag, value in (("-o", obj), ("-MF", dep), ("-ivfsoverlay", vfs)):
            args[args.index(flag) + 1] = str(value)
        subprocess.run(args, env=env, check=True)
        symbol_table = subprocess.check_output([clang.with_name("nm.exe"), obj], env=env, text=True)
        if basename in symbols:
            need(symbols[basename] in symbol_table, "Missing capture route in " + basename)
        deps = dep.read_text().replace("\\ ", " ").replace("\\", "/")
        observed_deps.update(name for name in changes if (original / name).as_posix() in deps)
        index, = (i for i, path in enumerate(objects) if path.name == obj.name)
        objects[index] = obj
        built[basename] = digest(obj)
    need(observed_deps == set(changes), "Missing changed source dependency")
    response = out / "link.rsp"
    response.write_text("\n".join(f'"{p.as_posix()}"' for p in objects) + "\n")
    pending = out / (Path(exe_name).stem + "-link-output.exe")
    link(flags, env, response, pending)
    dependencies = imports(pending, clang.with_name("objdump.exe"), env)
    need(dependencies == parent["imports"], "Unexpected import difference")
    for name, sha in changes.items():
        pinned(paths[name], sha)
    exe = here / exe_name
    os.replace(pending, exe)
    staged = MATCH / "2nx2navi" / exe.name
    with tempfile.TemporaryDirectory(dir=out) as temp:
        temp_link = Path(temp) / exe.name
        os.link(exe, temp_link)
        os.replace(temp_link, staged)
    need(exe.samefile(staged), "Staging failed")
    sha = digest(staged)
    save(here / "build.json", dict(version=(here / "VERSION").read_text().strip(), parent=parent_sha, sha256=sha,
         parent_receipt_sha256=parent_receipt, parent_link_reproduced=True, parent_objects_count=len(objects),
         unchanged_objects=len(objects) - len(built), sources=changes, units=list(built), objects=built,
         imports=dependencies, overlay_sha256=digest(vfs), response_sha256=digest(response),
         staged_path=str(staged), staged_hard_link=True, game_run=False))
    print("Staged", sha, "from", len(built), "rebuilt units", flush=True)


if __name__ == "__main__":
    build()
