"""Rebuild the three changed units against the measured WIP 14 executable."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
SUITE = HERE.parent / "replay-suite"
BASE = HERE.parent / "texture-reuse"
sys.path.insert(0, str(SUITE))
from build_overlay import FLAGS, ORIGINAL, PRIMARY, sha

UNITS = ("vk_exec_draw.c", "vk_texture.c", "fresh_deps.c")


def build():
    parent = json.loads((BASE / "build.json").read_bytes())
    assert sha(BASE / "ocarina-texture-reuse.exe") == parent["sha256"] == "b04bcb81dbad137ae572abf031cd42ffeeff675f328f9c031e2d548b9df3e400"
    dest = HERE / "objects"
    dest.mkdir(exist_ok=True)
    overlay = json.loads((BASE / "objects/overlay.json").read_bytes())
    roots = {entry["name"]: entry for entry in overlay["roots"]}
    changes = {}
    expected = PRIMARY["effective_source_inputs"] | json.loads((SUITE / "build.json").read_bytes())["sources"] | parent["sources"]
    for path in sorted((HERE / "source/runtime").iterdir()):
        name = path.relative_to(HERE / "source").as_posix()
        entry = roots[(ORIGINAL / name).as_posix()]
        assert sha(Path(entry["external-contents"])) == expected[name], name
        entry["external-contents"] = path.as_posix()
        changes[name] = sha(path)
    vfs = dest / "overlay.json"
    vfs.write_text(json.dumps(overlay))
    objects = [Path(line.strip('"')) for line in (BASE / "objects/link.rsp").read_text().splitlines()]
    assert len(objects) == 736
    env = dict(os.environ)
    clang = Path(FLAGS["compile"]["vk_exec_draw.c"][0])
    env["PATH"] = str(clang.parent) + os.pathsep + env["PATH"]

    def compile_unit(unit):
        name = "rt_" + Path(unit).stem + ".o"
        idx, = [i for i, obj in enumerate(objects) if obj.name == name]
        target = dest / name
        command = PRIMARY["compile"].get(unit) or FLAGS["compile"].get(unit) or FLAGS["compile"]["vk_exec.c"]
        args = list(command)
        args[-1] = str(ORIGINAL / "runtime" / unit)
        for flag, path in (("-o", target), ("-MF", target.with_suffix(".d")), ("-ivfsoverlay", vfs)):
            args[args.index(flag) + 1] = str(path)
        subprocess.run(args, env=env, check=True)
        return idx, target

    with ThreadPoolExecutor(max_workers=3) as pool:
        replacements = list(pool.map(compile_unit, UNITS))
    for idx, target in replacements:
        objects[idx] = target
    rsp = dest / "link.rsp"
    rsp.write_text("\n".join('"' + path.as_posix() + '"' for path in objects) + "\n")
    exe = HERE / "ocarina-address-index.exe"
    pending = HERE / "link-output.exe"
    args = [a for a in FLAGS["link"] if not a.startswith("-Wl,-Map,") and a != "-Wl,--trace"]
    args[args.index("-o") + 1] = str(pending)
    args[next(i for i, a in enumerate(args) if a.startswith("@"))] = "@" + str(rsp)
    subprocess.run(args, env=env, check=True)
    os.replace(pending, exe)
    manifest = dict(version=(HERE / "VERSION").read_text().strip(), parent=parent["sha256"],
                    sha256=sha(exe), sources=changes, units=UNITS, unchanged_objects=len(objects)-len(UNITS))
    (HERE / "build.json").write_text(json.dumps(manifest, indent=2))
    print(manifest["version"], manifest["sha256"])


if __name__ == "__main__":
    build()
