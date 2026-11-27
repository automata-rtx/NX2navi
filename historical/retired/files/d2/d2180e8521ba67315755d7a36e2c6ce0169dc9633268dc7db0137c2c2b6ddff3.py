"""Run the actual fixed/mirror carrier selector with controlled retirement and real mapped identities."""

from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent
LEAF = HERE.parent
PARENT = LEAF.parent / "resource-core-hybrid-11"
manifest_path = PARENT / "input-manifest.json"
proof = json.loads((PARENT / "verified-build.json").read_bytes())
assert sha256(manifest_path.read_bytes()).hexdigest() == proof["input_manifest_sha256"]
manifest = json.loads(manifest_path.read_bytes())
inputs = PARENT / "inputs/runtime"
backing = inputs / "resource_core_backing.c"
def digest(path):
    return sha256(path.read_bytes()).hexdigest()
assert digest(backing) == manifest["effective_source_inputs"]["runtime/resource_core_backing.c"]
clang = Path(manifest["compile"]["resource_core_registry.c"][0])
exe = HERE / "owner-check.exe"
args = [str(clang), "-std=gnu11", "-O2", "-fsanitize=undefined", "-fsanitize-trap=undefined",
        "-DRC_BACKING_SINGLE_THREADED=1", "-I", str(LEAF / "packet"), "-I", str(inputs),
        str(HERE / "owner.c"), str(backing), "-o", str(exe)]
env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ.get("PATH", ""))
subprocess.run(args, check=True, env=env)
result = subprocess.run([str(exe)], check=True, env=env, stdout=subprocess.PIPE, text=True)
paths = [HERE / "owner.c", backing, LEAF / "packet/vk_regular_device_memory.inc", LEAF / "packet/vk_regular_device_buffer.h"]
(HERE / "owner-check.json").write_text(json.dumps({"parent": proof["sha256"], "inputs": {str(p): digest(p) for p in paths},
    "fixture": digest(exe), "exit_code": result.returncode, "output": result.stdout}, indent=2) + "\n", encoding="utf-8")
print(result.stdout, end="")

