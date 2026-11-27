"""Check the assembled candidate, driver-level worker ordering, and benchmark preflight without starting the game."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

here = Path(__file__).resolve().parent
root = here.parents[2]
manifest = json.loads((here/"build.json").read_bytes())
tools = root/".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
compiler = json.loads(tools.read_bytes())["compile"]["vk_exec.c"][0]
tests = [
    ("state history and ordering", "tests/check_state.py"),
    ("texture windows, frontier and registry", "tests/check_texture_rechecks.py"),
    ("draw packets and partial updates", "tests/check_draw_packets.py"),
    ("ordinary and mixed prepared bindings", "source/tests/prepared_read_only_check.py", compiler),
    ("worker ordering with callbacks and a windowless Vulkan device", "tests/check_named_recording.py"),
    ("presentation gaps and hitch rejection", "tests/check_diagnostics.py"),
    ("instrumented draw syntax", "tests/check_draw_units.py", "--diagnostics"),
    ("staged build, settings, saves and routes", "bench_candidate.py", "preflight")
]
results = {}
for name, script, *args in tests:
    result = subprocess.run([sys.executable, "-B", str(here/script), *args],
                            env={**os.environ, "PYTHONDONTWRITEBYTECODE":"1"}, capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError(name + "\n" + result.stdout[-1800:] + result.stderr[-2400:])
    results[name] = "passed"
    print(name, "passed", flush=True)
for key, expected in manifest["sources"].items():
    if hashlib.sha256((here/"source"/key).read_bytes()).hexdigest() != expected:
        raise ValueError("Source changed since link: "+key)
deps = "\n".join(p.read_text(errors="replace").replace(chr(92),"/") for p in (here/"objects").glob("*.d"))
missing = [k for k in manifest["sources"] if "/"+k+" " not in deps and "/"+k+"\n" not in deps]
if missing:
    raise ValueError("Changed inputs absent from compiler dependencies: "+str(missing))
exe = here/"ocarina-replay-candidate.exe"
with exe.open("rb") as f:
    if hashlib.file_digest(f, "sha256").hexdigest() != manifest["sha256"]:
        raise ValueError("Executable changed since link")
receipt = dict(version=manifest["version"], executable_sha256=manifest["sha256"], headless_checks=results,
               changed_sources_verified=len(manifest["sources"]), rebuilt_units=manifest["units"],
               game_run=False, benchmark_approval_pending=True)
(here/"readiness.json").write_text(json.dumps(receipt, indent=2))
