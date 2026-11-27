"""Run only the candidate, reusing the frozen route fixtures and existing warm caches."""
import argparse
import gzip
import json
import os
from pathlib import Path
import sys
from threading import Thread

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
from aggregate_match import audit,pair_routes
from compact_warmups import RUNS
from match_run import NX,run,verify_runtime
from match_score import need,validate_inputs
from match_stutter import inspect_stutter
from visual_check import watch


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("stage",choices=["preflight","verify","warm","score","audit"])
    parser.add_argument("--scene",choices=["kokiri","field"])
    parser.add_argument("--index",type=int,default=1)
    args=parser.parse_args()
    os.environ["MATCH_NX_REPLAY_CANDIDATE"]="1"
    os.environ["MATCH_NX_REPLAY_SUITE"]="1"
    manifest=json.loads((HERE/"build.json").read_bytes())
    binary=manifest["sha256"]
    prefix=binary[:10]
    exe=HERE/"ocarina-replay-candidate.exe"
    staged=NX/exe.name
    if not staged.exists():
        os.link(exe,staged)
    elif not exe.samefile(staged):
        from match_score import sha
        old=sha(staged)
        old_manifest=HERE/("build-"+old[:10]+".json")
        prior_release=HERE.with_name("replay-candidate")/"build.json"
        need(any(p.is_file() and json.loads(p.read_bytes())["sha256"]==old for p in (old_manifest,prior_release)),
             "Unknown staged candidate")
        replacement=NX/"replay-stage.tmp"
        os.link(exe,replacement)
        os.replace(replacement,staged)
    verify_runtime("nx")
    if args.stage=="preflight":
        for scene in ("kokiri","field"):
            checked=validate_inputs(scene)
            print(scene, "verified save files",len(checked["input_save_sha256"]),"route",checked["route_sha256"][:12])
        print("Verified staged executable and matched settings",binary)
        return
    if args.stage=="audit":
        prior=json.loads((HERE.parent/"comparison/qualification.json").read_bytes())["attempts"]
        prior=[r for r in prior if r["engine"]=="fork" and r["status"]=="qualified"]
        assert len(prior)==6
        for r in prior:
            r["details"].pop("paired_position_checks",None)
        candidate=[audit(f.parent) for f in sorted(RUNS.glob(f"scored-replay-{prefix}-*/nx-*/run.json"))]
        pair_routes(prior+candidate)
        rows=[{k:r[k] for k in ("attempt","scene","status","errors","streams")} for r in candidate]
        (HERE/"scores.json").write_text(json.dumps(rows,indent=2))
        for r in rows: print(r["attempt"],r["scene"],r["status"],r["errors"])
        return
    Thread(target=watch,daemon=True).start()
    if args.stage=="verify": indices=[1]
    elif args.stage=="warm": indices=[2,3]
    else: indices=range(args.index,args.index+1 if args.scene or args.index!=1 else 4)
    for i in indices:
        order=("kokiri","field") if i%2 else ("field","kokiri")
        for scene in [args.scene] if args.scene else order:
            if args.stage=="score":
                for j in range(1,4):
                    prior=RUNS/f"replay-warm-{prefix}-{j:02}"/f"nx-{scene}"/"warmup.json"
                    w=json.loads(prior.read_bytes())
                    need(w["completed_movement"] and w["executable_sha256"]==binary,"Missing completed candidate warm-up")
                label=f"scored-replay-{prefix}-{i:02}"
            else:
                label=f"replay-warm-{prefix}-{i:02}"
            result=run(scene,"nx",label)
            folder=RUNS/label/f"nx-{scene}"
            metrics=result["metrics"]
            report=dict(attempt=label,scene=scene,app_frames=metrics["last_present"]-metrics["first_present"])
            if args.stage in ("verify","score"):
                log=gzip.open(folder/"game.log.gz","rt",errors="replace").read()
                gate=inspect_stutter(scene,"nx",folder,log,metrics)
                report["stutter"]=gate["state"]
                print(json.dumps(report),flush=True)


if __name__=="__main__":
    main()
