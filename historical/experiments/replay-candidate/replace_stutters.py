"""Repeat only routes with rejected captures, using the same benchmark entry point."""
import json
from pathlib import Path
import subprocess
import sys

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
from aggregate_match import audit
from compact_warmups import RUNS

def main():
    prefix=json.loads((HERE/"build.json").read_bytes())["sha256"][:10]
    for scene in ("kokiri","field"):
        for _ in range(3):
            closed=sorted(RUNS.glob(f"scored-replay-{prefix}-*/nx-{scene}/run.json"))
            assert len(closed)>=3
            good=0
            for path in closed:
                audit_result=audit(path.parent)
                if audit_result["status"] in ("qualified","measured_pending_review"):
                    good+=1
                elif audit_result["status"] not in ("excluded_compile_stutter","unresolved_compile_evidence"):
                    raise RuntimeError(f"Review {scene} {path.parent.parent.name}: {audit_result['status']} {audit_result['errors']}")
            if good==3:break
            if good>3:raise RuntimeError("Already have more than three clean captures")
            index=max(int(p.parent.parent.name.split("-")[-1]) for p in closed)+1
            print(f"{scene}: {good}/3 stutter-clean; replacement {index}",flush=True)
            subprocess.run([sys.executable,"-B",str(HERE/"bench_candidate.py"),"score","--scene",scene,"--index",str(index)],check=True)

if __name__=="__main__":
    main()
