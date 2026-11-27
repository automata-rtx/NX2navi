
"""Compose the existing named-table work and exact part retirements over the verified scene checkpoint."""
from hashlib import sha256
from pathlib import Path
import json
import re
import subprocess

HERE = Path(__file__).resolve().parent
OLD = HERE.parent / "resource-core-hybrid-12d"
SCENE = HERE.parent / "resource-core-hybrid-scene-parts"
BASE = OLD / "baseline-60e58dbb/runtime"
OUTPUT = HERE / "composition/runtime"

PARENT="5eb80e97f08581b84a4e54501f5760c74963413143550adab1f9a5f1547ae54b"
actual = json.loads((SCENE / "verified-build.json").read_text())
assert actual["sha256"] == PARENT
parent_manifest=json.loads((SCENE/"input-manifest.json").read_text())
active={}
for root in (OLD/"inputs/runtime", HERE/"table-source/runtime", HERE/"part-source/runtime"):
    active.update({file.name:file for file in root.iterdir() if file.is_file()})
parent_lane={file.name:file for file in (SCENE/"lane/runtime").iterdir() if file.is_file()}
conflict = re.compile(r"^<<<<<<< 12e\n(.*?)^\|\|\|\|\|\|\| 60e\n.*?^=======\n(.*?)^>>>>>>> 5eb\n",re.M|re.S)
choices = {
    "vk.h": ("named",),
    "vk_texture_lifetime.h": ("named",),
    "vk_exec.h": ("exec-h",),
    "vk_exec.c": ("scene","named","named","named","named","named"),
    "vk_exec_draw.c": ("scene","scene"),
    "vk_texture_uses.h": ("named",),
}

def combine(file, original, named, scene):
    proc=subprocess.run(["git","merge-file","--diff3","-p","-L","12e","-L","60e","-L","5eb",
        str(named),str(original),str(scene)],capture_output=True)
    if proc.returncode >= 128:
        raise RuntimeError(proc.stderr.decode())
    out=proc.stdout.decode("utf8").replace("\r\n","\n")
    count=[0]
    def resolve(m):
        i=count[0]
        count[0]+=(1)
        resolution=choices[file][i]
        new, accepted = m.groups()
        if resolution=="named":
            return new
        if resolution=="scene":
            return accepted
        assert resolution=="exec-h"
        extra=tuple(line for line in accepted.splitlines(True) if line not in new.splitlines(True))
        assert all("vk_exec_snapshot_inherited" in line or "vk_exec_continuation_issued" in line for line in extra)
        return new+"".join(extra)
    out = conflict.sub(resolve,out)
    assert count[0] == proc.returncode == len(choices.get(file,())), (file,count[0],proc.returncode)
    assert "<<<<<<<" not in out and ">>>>>>> 5eb" not in out, file
    if file == "vk_exec.c":
        anchor = "static void cont_drop_target_pins(Cont *c) {"
        if out.count(anchor) == 2:
            second = out.index(anchor, out.index(anchor) + len(anchor))
            end = out.index("static void cont_free(", second)
            assert "cont_sampler(c->st)" in out[second:end]
            out = out[:second] + out[end:]
        assert out.count(anchor) == 1 and "cont_sampler(c->st)" not in out
    return out

OUTPUT.mkdir(parents=True,exist_ok=True)
files={}
for name,path in sorted(active.items()):
    original=BASE/name
    parent=parent_lane.get(name,original)
    if name in parent_lane:
        receipt=parent_manifest["effective_source_inputs"][f"runtime/{name}"]
        assert sha256(parent.read_bytes()).hexdigest()==receipt, (name,"unverified parent")
        if path.read_text(encoding="utf8")==parent.read_text(encoding="utf8"):
            continue
        if name in ("resource_command_effects.h", "resource_command_effects.c"):
            # The only alternate delta is the actual no-emission assertion consumed by the prefix gate.
            result = path.read_text(encoding="utf8")
            assert "resource_effects_unrecorded" in result and "resource_effects_unrecorded" not in parent.read_text(encoding="utf8")
        else:
            result=combine(name,original,path,parent)
        if result==parent.read_text(encoding="utf8"):
            continue
        content=result.encode("utf8")
    else:
        if parent.is_file() and path.read_text(encoding="utf8")==parent.read_text(encoding="utf8"):
            continue
        content=path.read_bytes()
    (OUTPUT/name).write_bytes(content)
    files[f"runtime/{name}"]={"sha256":sha256(content).hexdigest()}

assert {file.name for file in OUTPUT.iterdir()}=={Path(name).name for name in files}, "Unexpected old output member"
summary={"parent_exe_sha256":PARENT, "layout_changes":False, "files":files,
         "source_ancestor_sha256":actual["parent_exe_sha256"],
         "verified_parent_source_sha256":actual["archive_sha256"],
         "named_predecessor_exe_sha256":"a186fd3108e04da64fd24066577d6de047428a3267683bb0c6e4045118459f9d"}
(HERE/"composition-manifest.json").write_text(json.dumps(summary,indent=2)+"\n",encoding="utf8")
print(f"Composed {len(files)} exact renderer files over {PARENT[:8]}")

