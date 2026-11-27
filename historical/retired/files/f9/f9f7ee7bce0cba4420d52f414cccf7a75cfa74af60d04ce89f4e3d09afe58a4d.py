"""Clang syntax check on the deployed 08 input mapping plus the optional observer."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent
STAGE = HERE.parent
p = argparse.ArgumentParser(description=__doc__)
p.add_argument("--proposal", type=Path, default=HERE / "verify")
p.add_argument("--production", type=Path)
args = p.parse_args()
out = args.proposal.resolve()
manifest = json.loads((STAGE / "input-manifest.json").read_text())
command = manifest["compile"]["vk_texture.c"].copy()
virtual_runtime = Path(command[-1]).parent
mapping = json.loads((STAGE / "overlay.json").read_text())
layers = [args.production.resolve(), out / "runtime"] if args.production else [out / "runtime"]
for f in (f for layer in layers for f in layer.iterdir() if f.is_file()):
    source = (virtual_runtime / f.name).as_posix()
    mapping["roots"] = [r for r in mapping["roots"] if r["name"] != source]
    mapping["roots"].append({"type":"file","name":source,"external-contents":f.as_posix()})
overlay = out / "overlay.json"
overlay.write_text(json.dumps(mapping), encoding="utf-8")
command[command.index("-ivfsoverlay") + 1] = str(overlay)
command[command.index("-o"):command.index("-o") + 2] = ["-fsyntax-only"]
command.remove("-c")
command.remove("-MD")
for flag in ("-MF", "-MT"):
    i = command.index(flag)
    del command[i:i+2]
env = dict(os.environ)
env["PATH"] = str(Path(command[0]).parent) + os.pathsep + env.get("PATH","")
for name in ("vk_exec_draw.c", "vk_memory.c", "vk_pipeline.c"):
    command[-1] = str(virtual_runtime / name)
    subprocess.run(command,cwd=out,env=env,check=True)
    print("Captured Clang flags passed:", name)

proof = {
  "production_inputs": {p.name: sha256(p.read_bytes()).hexdigest() for p in args.production.iterdir() if p.is_file()}
      if args.production else {},
  "proposal_inputs": {p.name: sha256(p.read_bytes()).hexdigest() for p in (out / "runtime").iterdir() if p.is_file()},
  "checked": ["vk_exec_draw.c", "vk_memory.c", "vk_pipeline.c"],
}
(out / "source-verification.json").write_text(json.dumps(proof, indent=2) + "\n")