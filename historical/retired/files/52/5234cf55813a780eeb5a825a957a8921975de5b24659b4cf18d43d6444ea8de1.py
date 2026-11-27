"""Stage the image owner's reviewed MRT mixed LOAD probe onto the immutable wide candidate."""
import hashlib
import json
import shutil
import subprocess
from pathlib import Path

root = Path.cwd()
base = root/"build/next-joint-foundation-wide"
target = root/"build/diagnostic-next7-mrt-mixed-load"
image = Path("D:/NX2NaviPrivateDiagnostics/resource-path-image-lifetime/mixed-load-mrt-probe")
frozen = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/base.name/"worktree-frozen"
target.mkdir(exist_ok=True)
source = Path("runtime/vk_exec_probe.c")

def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

hashes = json.loads((image/"hashes.json").read_text())
capture = json.loads((base/"live-capture.json").read_text())
verified = json.loads((base/"checkpoint-verification.json").read_text())
patch = target/"reviewed.patch"
shutil.copy2(image/"paired-review.patch",patch)
assert digest(patch) == "c4bf27969e69bd53f8f5951090cfab6b1f2de3a51927a1329fe65e2ff36aa038" == hashes["patch"]
review = target/"archive-overlay"
staged = review/source
staged.parent.mkdir(exist_ok=True,parents=True)
shutil.copy2(frozen/source,staged)
before = digest(staged)
assert before == capture["worktree_paths"][source.as_posix()]
subprocess.run(["git","apply","--check","--no-index",str(patch)],cwd=review,check=True)
subprocess.run(["git","apply","--no-index",str(patch)],cwd=review,check=True)
after = digest(staged)
original, reviewed = hashes[source.as_posix()]
if before == original:
    assert after == reviewed
spec = {
    "label":"MRT mixed LOAD with disjoint native color and depth peers",
    "chain":[{"directory":base.name,"exe_sha256":verified["exe_sha256"],"archive_sha256":verified["archive_sha256"]}],
    "files":{source.as_posix():{"original":before,"result":after,"payload":str(staged)}},
    "recompile":[source.as_posix()],"patch":patch.name,"patch_sha256":digest(patch),"private_artifacts":True,
}
(target/"diagnostic.json").write_text(json.dumps(spec,indent=2)+"\n")
s = (base/"run_probe.py").read_text()
edits = [
    ("choices=range(1, 15)","choices=range(1, 16)"),
    ('        if options.current_image_alias == 14:',
     '        if options.current_image_alias == 15:\n'
     '            meta["native_checks_passed"] &= ("mode 15 existing 128x64 mixed LOAD" in text and\n'
     '                "247 actual draw pixels and 8192 exact current pixels (canceled 0)" in text and\n'
     '                "8192 unchanged second-color pixels and 247 native depth writes" in text)\n'
     '        elif options.current_image_alias == 14:'),
]
for old,new in edits:
    assert s.count(old) == 1, old
    s=s.replace(old,new)
test = target/"run_probe.py"
compile(s,str(test),"exec")
test.write_text(s)
for name in ("terminal_report.py","run_correctness.py","fg_companion.py","resource-path-game-stage.json"):
    shutil.copy2(base/name,target/name)
print(target)
