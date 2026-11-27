import difflib, hashlib, json, os, subprocess, sys
from pathlib import Path
from tempfile import TemporaryDirectory
root=Path.cwd()
build=root/"build"
harness=build/"private-paired-renderer-refusals"
sys.path.insert(0,str(harness))
from terminal_report import graphics_terminal
term="vk: required graphics preparation failed: no valid prepared manifest (op 49, submission 160, operation 9)"
lines=["[host] vk: bitmap source result read=159/18 stale","[host] vk: sampled mapping refusal read 160/18 provider-ready",
       "[host] vk: bitmap source result read=160/18 acquire-gate=host-valid",term]
markers={"mapping":["sampled mapping refusal"],"mesh":["bitmap source result"]}
actual=graphics_terminal(lines,markers)
assert actual["typed_receipt"] is None and actual["operation"]==9
assert [x["line"] for x in actual["failure_receipts"]["mesh"]]==[3]
assert [x["line"] for x in actual["failure_receipts"]["mapping"]]==[2]
assert graphics_terminal(lines[:-1],markers) is None
base="next-joint-native-mesh-bitmap-defaults"
frozen=Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/base/"worktree-frozen"
leaf="runtime/vk_exec.c"
original=(frozen/leaf).read_bytes()
s=original.decode()
digest=lambda b:hashlib.sha256(b).hexdigest()
with TemporaryDirectory(prefix="paired-harness-packets-",dir=build) as temporary:
    a=Path(temporary)
    target=Path(temporary).name+"-out"
    specs=[]
    for number, anchor in enumerate(("static void pass_begin(VkExec *ex,", "void vk_exec_required_graphics_unavailable(VkExec *ex,")):
        assert anchor in s
        position=s.index(anchor)
        copy=s[:position]+f"/* private harness overlap control {number} */\n"+s[position:]
        patch="".join(difflib.unified_diff(s.splitlines(True),copy.splitlines(True),"a/"+leaf,"b/"+leaf)).encode()
        p=a/f"{number}.patch"
        p.write_bytes(patch)
        manifest=a/f"{number}.json"
        manifest.write_text(json.dumps(dict(files={leaf:dict(original=digest(original),result=digest(copy.encode()))},
            patch=p.name,patch_sha256=digest(patch))))
        specs.append(manifest)
    cfg=dict(os.environ,GIT_CONFIG_COUNT="1",GIT_CONFIG_KEY_0="core.autocrlf",GIT_CONFIG_VALUE_0="true")
    subprocess.run([sys.executable,"-B",str(harness/"stage.py"),base,target,*map(str,specs)],env=cfg,check=True)
    result=(build/target/"archive-overlay"/leaf).read_bytes()
    assert result.count(b"private harness overlap control")==2
    assert b"\r\n" not in result
print("Pinned first failure, stale receipt rejection, no-terminal control, two exact compiled-source edits joined in LF with ambient autocrlf enabled.")

