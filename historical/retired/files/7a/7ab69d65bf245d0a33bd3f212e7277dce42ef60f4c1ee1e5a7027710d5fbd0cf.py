"""Run the production tone-map owner under controlled Vulkan allocation dispositions."""
import json
import os
from hashlib import sha256
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
stage = HERE.parent
parent = Path(sys.argv[1])
manifest = json.loads((parent / "input-manifest.json").read_bytes())
proof = json.loads((parent / "verified-build.json").read_bytes())
receipt = json.loads((stage / "composed.json").read_bytes())
source = (stage / "lane/runtime/vk_tonemap.c").read_bytes()
assert receipt["parent"] == proof["sha256"]
assert sha256(source).hexdigest() == receipt["output_sha256"]["runtime/vk_tonemap.c"]
code = source.decode()
start = code.index("static int tm_out(")
end = code.index("\n}\n", start) + 3
template = (HERE / "tonemap.c").read_text(encoding="utf-8")
assert template.count("// exact tm_out") == 1
fixture = HERE / "checked-toneout.c"
fixture.write_text(template.replace("// exact tm_out", code[start:end]), encoding="utf-8")
clang = Path(manifest["compile"]["vk_exec_draw.c"][0])
exe = HERE / "toneout-check.exe"
flags = [str(clang), "-std=gnu11", "-O2", "-fsanitize=undefined", "-fsanitize-trap=undefined", str(fixture), "-o", str(exe)]
env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ.get("PATH", ""))
subprocess.run(flags, check=True, env=env)
run = subprocess.run([str(exe)], check=True, env=env, text=True, stdout=subprocess.PIPE)
(HERE / "toneout-check.json").write_text(json.dumps({"parent": proof["sha256"],
    "source_sha256": sha256(source).hexdigest(), "fixture_sha256": sha256(fixture.read_bytes()).hexdigest(),
    "compile": flags, "output": run.stdout}, indent=2) + "\n", encoding="utf-8")
print(run.stdout, end="")

