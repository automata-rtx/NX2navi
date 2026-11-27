from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
PARENT = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else BUILD / "resource-core-hybrid-native-physical-guards-on-segments-buffer-output"
PIN = json.loads((PARENT / "input-manifest.json").read_text())
BASE = PARENT / f"baseline-{PIN['parent_exe_sha256'][:8]}" / "runtime"
CAPTURE = json.loads((BUILD / "compatibility-9e33-current-allocator/input-manifest.json").read_text())
TEMPLATE = CAPTURE["compile"]["vk_texture.c"]
SOURCE = Path(TEMPLATE[-1]).parent
ENV = dict(os.environ, PATH=str(Path(TEMPLATE[0]).parent) + os.pathsep + os.environ["PATH"])
lane = json.loads((HERE / "lane.json").read_text())
assert lane["parent_exe_sha256"] == PIN["sha256"]
files = {}
layers = (BASE, PARENT / "inputs/runtime", BUILD / "resource-core-hybrid-native-copy-domain/writer-memory/runtime",
          HERE / "lane/runtime")
for layer in layers:
    files.update({p.name: p for p in layer.iterdir() if p.is_file()})
for path, proof in lane["files"].items():
    assert sha256(files[Path(path).name].read_bytes()).hexdigest() == proof["sha256"], path
roots = [{"type": "file", "name": str(SOURCE / name), "external-contents": str(path)}
         for name, path in sorted(files.items())]
overlay = HERE / "source-overlay.json"
overlay.write_text(json.dumps({"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots}))
units = ("resource_command_effects.c", "vk_exec_draw.c", "vk_exec.c", "vk_exec_xfer.c", "vk_memory.c", "vk_gpa.c", "vk_texture.c")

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

report = {"status": "passed", "units": completed,
          "files": {p.name: sha256(p.read_bytes()).hexdigest() for layer in layers[2:] for p in layer.iterdir() if p.is_file()}}
(HERE / "source-check.json").write_text(json.dumps(report, indent=2) + "\n")
print(completed)
