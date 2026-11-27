from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
from pathlib import Path
import subprocess
import sys


here = Path(__file__).resolve().parent
base = Path(sys.argv[1]).resolve()
leaf = here / "frontend"
pin = json.loads((base / "input-manifest.json").read_text())
inputs = json.loads((leaf / "source-inputs.json").read_text())
assert inputs["parent"] == pin["sha256"]
changed = inputs["outputs"]
vfs = json.loads((base / "overlay.json").read_text())
template = pin["compile"]["vk_exec_draw.c"]
for name, digest in changed.items():
    target = leaf / name
    assert sha256(target.read_bytes()).hexdigest() == digest
    active = (Path(template[-1]).parent / Path(name).name).as_posix()
    override = [entry for entry in vfs["roots"] if entry["name"].replace("\\", "/").casefold() == active.casefold()]
    if override:
        assert len(override) == 1
        override[0]["external-contents"] = target.as_posix()
    else:
        vfs["roots"].append({"type": "file", "name": active, "external-contents": target.as_posix()})
overlay = leaf / "syntax-overlay.json"
overlay.write_text(json.dumps(vfs, indent=2) + "\n", encoding="utf-8")
args = template.copy()
args[args.index("-ivfsoverlay") + 1] = str(overlay)
for option in ("-o", "-MF", "-MT"):
    start = args.index(option)
    del args[start:start + 2]
for option in ("-MD", "-c"):
    args.remove(option)
args.insert(1, "-fsyntax-only")
units = {Path(name).name for name in changed if name.endswith(".c")}
if "runtime/vk_native_custody_memory.inc" in changed:
    units.add("vk_memory.c")
units = sorted(units)


def verify(name):
    command = args.copy()
    command[-1] = str(Path(command[-1]).parent / name)
    subprocess.run(command, cwd=base, check=True)
    print(name)


with ThreadPoolExecutor(max_workers=3) as workers:
    list(workers.map(verify, units))
(leaf / "source-check.json").write_text(json.dumps({"parent": pin["sha256"], "outputs": changed, "units": units},
                                                 indent=2) + "\n", encoding="utf-8")
