from pathlib import Path
import hashlib
import json
import sys
from shutil import copyfile
import zipfile

witness,out=map(Path,sys.argv[1:])
parent=out.parent/"next-joint-ordinary-storage-and-typed-pools"
spec=json.loads((witness/"native-witness.json").read_text())
required=(parent/"verified-build.json",parent/"checkpoint-verification.json")
if any(not p.is_file() for p in required):
    print("Waiting for the verified normal executable and independently verified normal archive manifests")
    raise SystemExit(3)
build,checkpoint=(json.loads(x.read_text()) for x in required)
assert not build["diagnostic_overlay"]
assert build["sha256"]==checkpoint["exe_sha256"]
parent_archive=Path(checkpoint["archive"])
parent_bin=Path(build["exe"])
def digest_file(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f,"sha256").hexdigest()
assert checkpoint["archive_sha256"]==digest_file(parent_archive)
assert build["sha256"]==digest_file(parent_bin)
with zipfile.ZipFile(parent_archive) as refs:
    recorded=json.loads(refs.read("inputs-before.json"))
    assert recorded["worktree_paths"][spec["file"]]==spec["original"]
    archived_name="worktree/"+spec["file"]
    if archived_name in refs.namelist():
        assert hashlib.sha256(refs.read(archived_name)).hexdigest()==spec["original"]
    assert digest_file(Path(recorded["build_files"])/spec["file"])==spec["original"]
assert digest_file(out/"reviewed.patch")==spec["patch_sha256"]
assert digest_file(Path(spec["payload"]))==spec["result"]
staged_payload=out/"archive-overlay"/spec["file"]
staged_payload.parent.mkdir(parents=True,exist_ok=True)
copyfile(spec["payload"],staged_payload)
assert digest_file(staged_payload)==spec["result"]
value={"label":"Actual physically bound 2D and 3D storage selected through ordinary dispatch",
       "chain":[{"directory":parent.name,"exe_sha256":build["sha256"],"archive_sha256":checkpoint["archive_sha256"]}],
       "files":{spec["file"]:{"original":spec["original"],"result":spec["result"],"payload":str(staged_payload),"eol":"lf"}},
       "recompile":[spec["file"]],"private_artifacts":True,"patch":"reviewed.patch","patch_sha256":spec["patch_sha256"]}
(out/"diagnostic.json").write_text(json.dumps(value,indent=2)+"\n",encoding="utf-8")
print("Verified normal parent",build["sha256"],checkpoint["archive_sha256"])
