"""Compile the exact production raw-copy origin and part completion guards."""

import json
import os
from hashlib import sha256
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
assembly, parent = map(Path, sys.argv[1:])
source = assembly / "lane/runtime"
lane = json.loads((assembly / "composed.json").read_bytes())["output_sha256"]
manifest = parent / "input-manifest.json"
proof = json.loads((parent / "verified-build.json").read_bytes())
assert sha256(manifest.read_bytes()).hexdigest() == proof["input_manifest_sha256"]
inputs = {}

fixture = (HERE / "readback.c").read_text(encoding="utf-8")
for name, file, start, end in (
    ("hold", "memory.c", "int mem_raw_readback_hold(", "\n}"),
    ("part", "resource_command_effects.c", "typedef struct EffectPartDisposition", "} EffectPartDisposition;"),
    ("type", "resource_command_effects.h", "typedef struct ResourceRawReadback", "} ResourceRawReadback;"),
    ("gate", "resource_command_effects.c", "static int raw_readback_visible(", "\n}"),
):
    raw = (source / file).read_bytes()
    digest = sha256(raw).hexdigest()
    assert digest == lane["runtime/" + file]
    inputs[file] = digest
    text = raw.decode()
    low = text.index(start)
    high = text.index(end, low) + len(end)
    needle = "// " + name
    assert fixture.count(needle) == 1
    fixture = fixture.replace(needle, text[low:high])

generated = HERE / "checked-readback.c"
generated.write_text(fixture, encoding="utf-8")
clang = Path(json.loads(manifest.read_bytes())["compile"]["resource_command_effects.c"][0])
exe = HERE / "readback-check.exe"
args = [str(clang), "-std=gnu11", "-O2", "-fsanitize=undefined", "-fsanitize-trap=undefined", str(generated), "-o", str(exe)]
env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ.get("PATH", ""))
subprocess.run(args, env=env, check=True)
result = subprocess.run([str(exe)], env=env, check=True, text=True, stdout=subprocess.PIPE)
(HERE / "readback-check.json").write_text(json.dumps({"parent": proof["sha256"], "sources": inputs,
    "fixture_sha256": sha256(generated.read_bytes()).hexdigest(), "output": result.stdout}, indent=2) + "\n", encoding="utf-8")
print(result.stdout, end="")
