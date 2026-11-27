import argparse
from difflib import unified_diff
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser()
parser.add_argument("field_patch", type=Path)
parser.add_argument("field_manifest", type=Path)
parser.add_argument("field_knob", help="NX2NAVI_ omitted")
opts = parser.parse_args()
out = Path(__file__).resolve().parent
repo = out.parents[1]
base = out.parent / "next-joint-retained-argument-mirror"
verification = json.loads((base/"checkpoint-verification.json").read_text())
frozen = Path(verification["archive"]).parent / "worktree-frozen"
widen_dir = out.parent / "private-widen-index-refusal"
widen_manifest = json.loads((widen_dir/"manifest.json").read_text())
field_data = json.loads(opts.field_manifest.read_text())
assert Path(field_data["base"]).resolve() == frozen.resolve()
field_files = {
    name: dict(base_sha256=identity["original"], overlay_sha256=identity["replacement"],
               file=str(opts.field_manifest.parent / name))
    for name, identity in field_data["replacements"].items()
}
manifests = [field_files, widen_manifest["files"]]
sources = set().union(*(m.keys() for m in manifests))
assert all(Path(path).parts[0] == "runtime" and Path(path).suffix == ".c" for path in sources)
assert opts.field_knob and opts.field_knob.isascii() and opts.field_knob.replace("_", "").isalnum()
composition = out / "archive-overlay"
composition.mkdir(exist_ok=True)
for name in sorted(sources):
    old = (frozen/name).read_bytes()
    digest = sha256(old).hexdigest()
    for manifest in manifests:
        if name in manifest:
            identity = manifest[name]
            assert digest == identity["base_sha256"], name
            assert sha256(Path(identity["file"]).read_bytes()).hexdigest() == identity["overlay_sha256"], name
    dest = composition/name
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_bytes(old)
inp = [opts.field_patch.resolve(), (widen_dir/"widen-refusal.patch").resolve()]
assert sha256(inp[1].read_bytes()).hexdigest() == widen_manifest["patch_sha256"]
# Apply only private, exact-base observation hunks. Shared TUs must compose without fuzz.
for patch in inp:
    subprocess.run(["git","-c","core.autocrlf=false","apply","--check","--whitespace=error",str(patch)],cwd=composition,env=dict(os.environ, GIT_CEILING_DIRECTORIES=str(out)),check=True)
    subprocess.run(["git","-c","core.autocrlf=false","apply","--whitespace=error",str(patch)],cwd=composition,env=dict(os.environ, GIT_CEILING_DIRECTORIES=str(out)),check=True)
rec = {}
diff = []
for name in sorted(sources):
    old, new = (frozen/name).read_bytes(), (composition/name).read_bytes()
    assert old != new and b"\r\n" not in old and b"\r\n" not in new
    rec[name] = dict(original=sha256(old).hexdigest(),result=sha256(new).hexdigest(),payload=str(composition/name))
    diff.extend(unified_diff(old.decode().splitlines(True),new.decode().splitlines(True),
                            fromfile="a/"+name,tofile="b/"+name))
p = out/"reviewed.patch"
p.write_bytes("".join(diff).encode())
assert p.stat().st_size < 65000
(out/"diagnostic.json").write_text(json.dumps(dict(label="First selected sample and widened index refusal",
    chain=[dict(directory=base.name,exe_sha256=verification["exe_sha256"],archive_sha256=verification["archive_sha256"])],
    files=rec,recompile=list(rec),patch=p.name,patch_sha256=sha256(p.read_bytes()).hexdigest(),
    private_artifacts=True, observation_patches={p.name:sha256(p.read_bytes()).hexdigest() for p in inp}),
    indent=2)+"\n")
p = out/"run_correctness.py"
body = p.read_text()
anchor = "    settings.update({'GRAPHICS_PREP_TRACE': '1', 'IMAGE_BASELINE_TRACE': '1'})"
assert body.count(anchor)==1
p.write_text(body.replace(anchor, anchor +
    f"\n    settings.update({opts.field_knob}='1', WIDEN_INDEX_TRACE='1')"))
print("Combined", len(rec), "verified runtime TUs and normal protected save runners")
