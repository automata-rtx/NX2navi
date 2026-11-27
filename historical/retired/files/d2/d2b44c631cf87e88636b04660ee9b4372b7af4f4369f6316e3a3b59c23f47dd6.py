"""Stage the verified narrow native 4 KiB provider-offset probe onto an immutable checkpoint."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--base", default="next-joint-foundation-wide")
parser.add_argument("--out", default="diagnostic-next7-writable-ssbo-selected-offset")
args = parser.parse_args()
assert all(re.fullmatch(r"[a-zA-Z0-9-]+", label) for label in (args.out, args.base))

root = Path.cwd()
base = root/"build"/args.base
out = root/"build"/args.out
out.mkdir(exist_ok=True)
frozen = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/args.base/"worktree-frozen"
source = Path("runtime/vk_exec_probe.c")
authored = Path(os.environ["TEMP"])/"navi-selected-imported-ssbo-wdl9nnlo/direct-offset-witness.patch"
patch = out/"reviewed.patch"
shutil.copy2(authored,patch)

def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

assert digest(patch) == "29237eda38c2bffd73f4e0db41e8079375115b73a940b5b65e5053e91d4ee495"
capture = json.loads((base/"live-capture.json").read_text())
verified = json.loads((base/"checkpoint-verification.json").read_text())
before = digest(frozen/source)
assert before == capture["worktree_paths"][source.as_posix()]
# Probe-only hunks are applied to the exact frozen source, preserving any reviewed disjoint fixture edits.
review = out/"archive-overlay"
staged = review/source
staged.parent.mkdir(exist_ok=True,parents=True)
shutil.copy2(frozen/source,staged)
subprocess.run(["git","apply","--check","--no-index",str(patch)], cwd=review, check=True)
subprocess.run(["git","apply","--no-index",str(patch)], cwd=review, check=True)
spec = {
    "label": "Actual writable native buffer binding with 4096 physical offset and 8192 guest alignment",
    "chain": [{"directory":args.base, "exe_sha256":verified["exe_sha256"], "archive_sha256":verified["archive_sha256"]}],
    "files": {source.as_posix(): {"original":before, "result":digest(staged), "payload":str(staged)}},
    "patch":patch.name, "patch_sha256":digest(patch), "recompile":[source.as_posix()], "private_artifacts":True,
}
(out/"diagnostic.json").write_text(json.dumps(spec, indent=2)+"\n")
for name in ("terminal_report.py","run_correctness.py","fg_companion.py","resource-path-game-stage.json"):
    shutil.copy2(base/name,out/name)
s = (base/"run_probe.py").read_text()
edits = [
    ('parser.add_argument("--storage-first-write", action="store_true")',
     'parser.add_argument("--storage-first-write", action="store_true")\nparser.add_argument("--storage-direct-offset", action="store_true")'),
    ('    ("present-only",',
     '    ("storage-direct-offset", options.storage_direct_offset, "PROBE_REQUIRED_FALLBACKS", "probe-vkexec: required typed fallbacks passed"),\n    ("present-only",'),
    ('if options.bc_only:',
     'if options.storage_direct_offset:\n    settings.update(MEMORY="import", VK_SSBO_ALIGN="8192", FEEDBACK="0")\nif options.bc_only:'),
    ('        if options.storage_first_write:',
     '        if options.storage_direct_offset:\n'
     '            meta["native_checks_passed"] &= (re.search(r"writable storage actual VkBuffer \\S+, offset 4096, driver \\d+, policy 8192", text) is not None and\n'
     '                all(f"{phase} storage write, same-scene native copy and guest bytes verified (mirror active 0)" in text for phase in ("direct", "indirect")))\n'
     '        if options.storage_first_write:'),
]
for old,new in edits:
    assert s.count(old)==1,old
    s=s.replace(old,new)
runner=out/"run_probe.py"
compile(s,str(runner),"exec")
runner.write_text(s)
print(out)
