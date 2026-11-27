
import gzip, hashlib, json, os, sys, tempfile
from pathlib import Path
sys.dont_write_bytecode=True
build = Path("build").resolve()
sys.path.insert(0, str(build))
from diagnostic_overlay_apply import apply_reviewed_patch
sys.path.insert(0, str(build/"next-joint-finite-dref-absence"))
from terminal_report import graphics_terminal
private = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-finite-dref-absence")
frozen = private / "worktree-frozen"
packet_dir = Path(os.environ["TEMP"])/"2nx2navi-tentative-producer-64f58"
packet=json.loads((packet_dir/"packet.json").read_text(encoding="utf-8"))
digest = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
patch=packet_dir/packet["patch"]
assert digest(patch)==packet["patch_sha256"]
with tempfile.TemporaryDirectory(prefix="mapped-image-producer-smoke-",dir=packet_dir) as t:
 root=Path(t)
 for name,record in packet["files"].items():
  src=frozen/name; assert digest(src)==record["original"]
  path=root/name; path.parent.mkdir(exist_ok=True); path.write_bytes(src.read_bytes())
 apply_reviewed_patch(root,patch,packet["files"],strict_whitespace=True)
 for name,record in packet["files"].items():
  assert digest(root/name)==record["result"]==digest(packet_dir/name)
settings={"NX2NAVI_"+key:value for key,value in packet["settings"].items()}
assert set(settings)=={"NX2NAVI_IMAGE_PRODUCER_TRACE_ADDRESS","NX2NAVI_IMAGE_PRODUCER_TRACE_OFFSET"}
code=(packet_dir/"runtime/resource_command_effects.c").read_text()
assert all(f'getenv("{key}")' in code for key in settings)

for label in ["field-sync-stock-visuals","kokiri-sync-stock-visuals"]:
 path=private/"diagnostic-runs"/label/"game.log.gz"
 with gzip.open(path,"rt",encoding="utf-8") as f: lines=f.read().splitlines()
 old=graphics_terminal(lines)
 assert old and old["image_selection"]["coverage_gate"]=="5"
 edge=f"{old['submission']}/{2*old['operation']}"
 output=old["image_selection"]["output"]
 trace=[f"[host] vk: image producer tentative read=123/56 output {output} events=1",
        f"[host] vk: image producer tentative read={edge} output {output} phase=scene-resolve"] + [f"[host] vk: image producer tentative read={edge} output {output} phase=actual ordinal={i}" for i in range(39)]
 insertion=next(i for i in range(old["line"]-8,old["line"]-1) if "required graphics attachment load " in lines[i])
 merged=lines[:insertion]+trace+lines[insertion:]
 parsed=graphics_terminal(merged,packet["markers"])
 assert parsed["image_selection"]["output"]==output
 got=parsed["failure_receipts"]["tentative_image_producer"]
 assert len(got)==40 and [entry["message"] for entry in got]==trace[1:]
 print(label,edge,output,"dynamic typed terminal receipt and marker passed")
print("Strict unchanged anchors, insertion-only patch digests, and harness environment verified")

