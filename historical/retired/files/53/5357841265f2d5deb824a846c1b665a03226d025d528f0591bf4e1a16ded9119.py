from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
PARENT = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else BUILD / "resource-core-hybrid-native-writer-set-on-residual"
PIN = json.loads((PARENT / "input-manifest.json").read_text())
BASE = PARENT / f"baseline-{PIN['parent_exe_sha256'][:8]}" / "runtime"
CAPTURE = json.loads((BUILD / "compatibility-9e33-current-allocator/input-manifest.json").read_text())
TEMPLATE = CAPTURE["compile"]["vk_texture.c"]
SOURCE = Path(TEMPLATE[-1]).parent
ENV = dict(os.environ, PATH=str(Path(TEMPLATE[0]).parent) + os.pathsep + os.environ["PATH"])
lane = json.loads((HERE / "lane.json").read_text())
assert lane["parent_exe_sha256"] == PIN["sha256"]
files = {}
for layer in (BASE, PARENT / "inputs/runtime", HERE / "lane/runtime"):
    files.update({p.name: p for p in layer.iterdir() if p.is_file()})
for path, proof in lane["files"].items():
    assert sha256(files[Path(path).name].read_bytes()).hexdigest() == proof["sha256"], path
import runpy
focus = HERE / "focused-native" / "syntax-source"
runpy.run_path(str(focus.parents[0] / "patch_probe.py"))["stage"](focus, lambda name: files[name].read_text(encoding="utf8"))
files.update({p.name:p for p in focus.iterdir() if p.is_file()})
roots = [{"type": "file", "name": str(SOURCE / name), "external-contents": str(path)}
         for name, path in sorted(files.items())]
overlay = HERE / "focused-native/syntax-overlay.json"
overlay.write_text(json.dumps({"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots}))
units = ("vk_exec.c", "vk_exec_probe.c")

def check(unit):
    args = CAPTURE["compile"].get(unit, TEMPLATE).copy()
    args[args.index("-ivfsoverlay") + 1] = str(overlay)
    output = args.index("-o")
    args[output:output + 2] = ["-fsyntax-only"]
    args.remove("-c")
    args[-1] = str(SOURCE / unit)
    subprocess.run(args, cwd=HERE, env=ENV, check=True)
    return unit

with ThreadPoolExecutor(max_workers=2) as pool:
    completed = list(pool.map(check, units))

report = {"status": "passed", "units": completed, "lane": lane}
(HERE / "focused-native/syntax-check.json").write_text(json.dumps(report, indent=2) + "\n")
print(report)


