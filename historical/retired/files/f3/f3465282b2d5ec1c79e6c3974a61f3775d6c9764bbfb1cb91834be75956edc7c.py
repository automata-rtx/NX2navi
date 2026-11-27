"""Compare the immutable combined checkpoint with the previous strict native candidate."""
from pathlib import Path
import hashlib
import json
import os
import subprocess
import sys

out = Path(__file__).resolve().parent
store = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")
previous = store / "next-joint-native-mesh-rmw-admission"
current = store / out.name
capture = json.loads((current / "live-capture.json").read_bytes())
before = json.loads((previous / "live-capture.json").read_bytes())
base_check = json.loads((previous / "checkpoint-verification.json").read_bytes())
assert capture["head"] == before["head"] == base_check["head"]
assert base_check["exe_sha256"] == "9fcef326a1bf54f4452b6d5862fcd485ab1147214f66fe2b5d36cb484a02c278"

a = before["worktree_paths"]
b = capture["worktree_paths"]
changed = {name: {"before": a.get(name), "after": b.get(name)}
           for name in sorted(a.keys() | b.keys()) if a.get(name) != b.get(name)}
assert not any(name.startswith(("recomp/", "include/")) for name in changed)
frozen = Path(capture["build_files"])
assert frozen == current / "worktree-frozen"
marker_inputs = ["runtime/rc_native_rmw_word.c", "runtime/rc_native_rmw_word.h",
                 "runtime/resource_core_inventory.c", "tests/native_mesh_rmw_marker_check.py"]

def sha(path):
    with Path(path).open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()

stock = store / "diagnostic-next7-foundation-full-observer/diagnostic-runs/field-sync-stock-visuals/terminal-mesh-shaders/mesh.spv"
assert sha(stock) == "cb0d2902f1f0b5c189a8cb0d909abb0f86f0828192ea76c22b016593d680b15a"
assert all(sha(frozen / name) == b[name] for name in marker_inputs)
validator = Path(os.environ["TEMP"]) / "navi-meshfb-capacity-20261119/tool-spirv-tools-3~1.4.363.0-1/ucrt64/bin/spirv-val.exe"
compiler = Path(json.loads((previous / "verified-build.json").read_bytes())["compiler"])
env = dict(os.environ, CC=str(compiler), PATH=os.pathsep.join((str(validator.parent), str(compiler.parent), os.environ["PATH"])))
process = subprocess.run([sys.executable, str(frozen / marker_inputs[-1]), str(stock)],
                         env=env, cwd=frozen, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
proof = dict(baseline=base_check, changed_paths=changed, captured_paths=len(b),
             marker_fixture=dict(compiler_sha256=sha(compiler), validator_sha256=sha(validator),
                                 stock_mesh_sha256=sha(stock), input_sha256={name:b[name] for name in marker_inputs},
                                 output=process.stdout.decode(errors="replace").strip(), exit_code=process.returncode))
record = json.dumps(proof, indent=2) + "\n"
(out / "baseline-comparison.json").write_text(record, encoding="utf-8")
(current / "baseline-comparison.json").write_text(record, encoding="utf-8")
print(f"Against 9fcef326: {len(changed)} changed paths among {len(b)} captured.")
for name in changed:
    print("  " + name)
print(proof["marker_fixture"]["output"])
process.check_returncode()