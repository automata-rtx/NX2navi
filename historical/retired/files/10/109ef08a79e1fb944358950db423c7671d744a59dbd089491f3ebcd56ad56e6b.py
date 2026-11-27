from hashlib import sha256
import json, os, subprocess
from pathlib import Path

ROOT = Path("build/resource-core-hybrid-device-buffer").resolve()
PARENT = ROOT.parent / "resource-core-hybrid-11"
PROOF = json.loads((PARENT / "verified-build.json").read_bytes())
MANIFEST_PATH = PARENT / "input-manifest.json"
MANIFEST = json.loads(MANIFEST_PATH.read_bytes())
assert sha256(MANIFEST_PATH.read_bytes()).hexdigest() == PROOF["input_manifest_sha256"]
HAVE = PARENT / "inputs/runtime"
REGISTRY = HAVE / "resource_core_registry.c"
assert sha256(REGISTRY.read_bytes()).hexdigest() == MANIFEST["effective_source_inputs"]["runtime/resource_core_registry.c"]
PICK = Path("tests/resource_core_buffer_producer_check.c")
OUT = ROOT / "focused-host"
OUT.mkdir(exist_ok=True)
source = OUT / PICK.name
contents = PICK.read_text(encoding="utf-8")
old = '#include "../runtime/resource_core_registry.c"'
assert contents.count(old) == 1
source.write_text(contents.replace(old, '#include "resource_core_registry.c"'), encoding="utf-8", newline="\n")
clang = Path(MANIFEST["compile"]["resource_core_registry.c"][0])
exe = OUT / "buffer-producer-check.exe"
args = [str(clang), "-std=gnu11", "-O2", "-fsanitize-trap=undefined", "-fsanitize=undefined",
        "-I", str(HAVE), "-I", str(PARENT / "baseline-fea898a1/runtime"), str(source), "-o", str(exe)]
env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ.get("PATH", ""))
subprocess.run(args, check=True, env=env)
run = subprocess.run([str(exe)], check=True, text=True, stdout=subprocess.PIPE, env=env)
(OUT / "registry-buffer-producer.json").write_text(json.dumps({"parent": PROOF["sha256"], "compile": args,
    "registry_sha256": sha256(REGISTRY.read_bytes()).hexdigest(), "upstream_test_sha256": sha256(PICK.read_bytes()).hexdigest(),
    "executable_sha256": sha256(exe.read_bytes()).hexdigest(), "exit_code": run.returncode,
    "output": run.stdout}, indent=2) + "\n", encoding="utf-8")
print(run.stdout, end="")

