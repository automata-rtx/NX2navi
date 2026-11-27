import argparse
from difflib import unified_diff
from hashlib import file_digest, sha256
import json
from pathlib import Path

p = argparse.ArgumentParser()
p.add_argument("packet", type=Path)
p.add_argument("identity", type=Path)
p.add_argument("patch", type=Path)
p.add_argument("patch_sha256")
p.add_argument("environment", nargs="+")
args = p.parse_args()
out = Path(__file__).resolve().parent
base = out.parent / "next-joint-compat-compute-samples"
verified = json.loads((base/"checkpoint-verification.json").read_text())
frozen = Path(verified["archive"]).parent / "worktree-frozen"
files, diff = {}, []
identity = json.loads(args.identity.read_text())
assert args.patch.is_file() and sha256(args.patch.read_bytes()).hexdigest()==args.patch_sha256.lower()
for name, values in identity.items():
    path = Path(name)
    assert path.parts[0]=="runtime" and len(path.parts)==2 and path.suffix in (".c",".h")
    original, overlay = (frozen/path).read_bytes(), (args.packet/path).read_bytes()
    assert b"\r\n" not in original and b"\r\n" not in overlay
    assert values["original"]==sha256(original).hexdigest() and values["result"]==sha256(overlay).hexdigest()
    dest = out/"archive-overlay"/path
    dest.parent.mkdir(parents=True,exist_ok=True)
    dest.write_bytes(overlay)
    files[name]=dict(original=values["original"],result=values["result"],payload=str(dest))
    diff.extend(unified_diff(original.decode().splitlines(True),overlay.decode().splitlines(True),
                fromfile="a/"+name,tofile="b/"+name))
patch=out/"reviewed.patch"
patch.write_bytes("".join(diff).encode())
diagnostic=dict(label="First depth LOAD ownership and producer refusal",
    chain=[dict(directory=base.name,exe_sha256=verified["exe_sha256"],archive_sha256=verified["archive_sha256"])],
    files=files,recompile=[name for name in files if name.endswith(".c")],
    patch=patch.name,patch_sha256=sha256(patch.read_bytes()).hexdigest(),private_artifacts=True)
(out/"diagnostic.json").write_text(json.dumps(diagnostic,indent=2)+"\n")
wrapper=out/"run_correctness.py"
text=wrapper.read_text()
anchor="    settings.update({'GRAPHICS_PREP_TRACE': '1', 'IMAGE_BASELINE_TRACE': '1'})"
assert text.count(anchor)==1
values=dict(item.split("=",1) for item in args.environment)
assert all(key.isascii() and key.replace("_","").isalnum() for key in values)
wrapper.write_text(text.replace(anchor,anchor+f"\n    settings.update({values!r})"))
print(diagnostic["patch_sha256"],len(files),len(diagnostic["recompile"]))
