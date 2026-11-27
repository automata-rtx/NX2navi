"""Repeat the validated single-area round trip once, then score its returned Kakariko route."""
from types import SimpleNamespace
import json
import session
from control import BASE,write_json
from correctness import checks
from analyze import audit

def benchmark(client,path,extra_visits=()):
    reference=json.loads((session.PROJECT/"build/area-history-diagnostic-runs/correctness-01/reference.json").read_text())
    reference.update(base=BASE,schema=1)
    checks(client,path,reference_override=reference,transition_settle_ms=2000,extra_visits=extra_visits)
    report=json.loads((client.root/"correctness.json").read_text())
    by_name={r["name"]:r for r in report["checks"]}
    write_json(client.root/"condition.json",dict(schema=1,condition="three-area-roundtrip" if extra_visits else "single-area-roundtrip",base=BASE,
        accepted=False,phase="recorded-awaiting-validation",reference=reference,
        aligned=by_name["normal-camera and player alignment"]["result"],
        measurement=by_name["timed walk and full camera turn"]["result"],route_file=report["route_file"],
        extra_visits=list(extra_visits),
        protocol="Field entrance, then listed extra visits; each has one-second partial camera pan and two-second settling pause; Kakariko entrance, alignment, clock, route."))
    report["correctness_only"]=False
    write_json(client.root/"correctness.json",report)

def main():
    root=session.prepare("roundtrip-benchmark-04")
    print("PREPARED",root,flush=True)
    session.calibrate=benchmark
    args=SimpleNamespace(condition="calibrate",reference=root/"reference.json",max_wall_seconds=180)
    session.launch(root,args)
    result=audit(root)
    print(json.dumps({k:result.get(k) for k in ["accepted","errors","whole","walk","opening10","turn_degrees","textures"]},indent=2),flush=True)
    if not result["accepted"]:raise SystemExit(1)

if __name__=="__main__":main()
