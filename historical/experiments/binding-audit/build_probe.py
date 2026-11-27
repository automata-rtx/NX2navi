"""Build an offline diagnostic from the WIP 12 objects, preserving its executable."""
import json
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
SUITE = HERE.parent / "replay-suite"
sys.path.insert(0, str(SUITE))
from build_overlay import FLAGS, ORIGINAL, PRIMARY, sha

parent = json.loads((SUITE / "build.json").read_bytes())
assert sha(SUITE / "ocarina-replay-candidate.exe") == parent["sha256"] == "2430819e2e0f078df7c34d2e0df0890ba1ed7ec09f26b3ad60687b04f3b0a114"
overlay = json.loads((SUITE / "objects/overlay.json").read_bytes())
files = {entry["name"]: entry["external-contents"] for entry in overlay["roots"]}
for name, digest in parent["sources"].items():
    assert sha(Path(files[(ORIGINAL / name).as_posix()])) == digest, name
for file in (HERE / "source/runtime").iterdir():
    files[(ORIGINAL / "runtime" / file.name).as_posix()] = file.as_posix()
overlay["roots"] = [dict(type="file", name=name, **{"external-contents": path}) for name,path in files.items()]
vfs = HERE / "overlay.json"
vfs.write_text(json.dumps(overlay))
objects = (SUITE / "objects/link.rsp").read_text().splitlines()
assert len(objects) == 736
env = dict(os.environ)
for unit in ("vk_exec_draw.c", "perf.c"):
    args = list(PRIMARY["compile"].get(unit) or FLAGS["compile"][unit])
    env["PATH"] = str(Path(args[0]).parent) + os.pathsep + os.environ["PATH"]
    obj = HERE / ("rt_" + Path(unit).stem + ".o")
    for key, value in (("-ivfsoverlay", vfs), ("-o", obj), ("-MF", obj.with_suffix(".d"))):
        args[args.index(key) + 1] = str(value)
    subprocess.run(args, env=env, check=True)
    idx, = [i for i,v in enumerate(objects) if Path(v.strip('"')).name == obj.name]
    objects[idx] = '"' + obj.as_posix() + '"'
rsp = HERE / "link.rsp"
rsp.write_text("\n".join(objects)+"\n")
exe = HERE / "ocarina-binding-audit.exe"
args = [v for v in FLAGS["link"] if not v.startswith("-Wl,-Map,") and v != "-Wl,--trace"]
args[args.index("-o")+1] = str(exe)
args[next(i for i,v in enumerate(args) if v.startswith("@"))] = "@" + str(rsp)
subprocess.run(args, env=env, check=True)
artifact = {"version":"Beta 1 - WIP 13", "purpose":"offline-built binding diagnostic", "parent":parent["sha256"],
            "sha256":sha(exe), "changed_objects":["rt_vk_exec_draw.o", "rt_perf.o"]}
(HERE / "build.json").write_text(json.dumps(artifact,indent=2))
print(artifact)
