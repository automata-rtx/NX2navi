"""One authorized diagnostic tour with three destinations before the Kakariko route."""
from types import SimpleNamespace
import json
import session
from benchmark_roundtrip import benchmark
from analyze import audit,compare
from control import write_json

VISITS=(
    ("KokiriForest_Child","EntrancePos"),
    ("DeathMountainTrail_Child","MountainTrail_KakarikoSide"),
)

def main():
    root=session.prepare("three-area-benchmark-01")
    print("PREPARED",root,flush=True)
    session.calibrate=lambda client,path:benchmark(client,path,extra_visits=VISITS)
    session.launch(root,SimpleNamespace(condition="calibrate",reference=root/"reference.json",max_wall_seconds=240))
    result=audit(root)
    print(json.dumps({k:result.get(k) for k in ("accepted","errors","whole","walk","opening10","turn_degrees","textures")},indent=2),flush=True)
    if not result["accepted"]:raise SystemExit(1)
    previous=json.loads((session.RUNS/"roundtrip-benchmark-04/analysis.json").read_text())
    comparison=compare(previous,result)
    write_json(root/"comparison-single-area.json",comparison)
    print("COMPARISON",json.dumps({k:v for k,v in comparison.items() if k!="trajectory_deviations"},indent=2),flush=True)

if __name__=="__main__":main()
