"""One standard-user correctness session, hard-limited to three minutes of game lifetime."""
from pathlib import Path
from types import SimpleNamespace
import json,time
import session
from control import write_json,distance,alignment_errors

def checks(client, reference_path, reference_override=None, transition_settle_ms=0, extra_visits=()):
    report={"correctness_only":True,"checks":[],"complete":False}
    destination=client.root/"correctness.json"
    def check(name, fn):
        t=time.monotonic()
        try:
            value=fn();report["checks"].append(dict(name=name,ok=True,seconds=time.monotonic()-t,result=value))
            print("PASS",name,flush=True);return value
        except Exception as e:
            report["checks"].append(dict(name=name,ok=False,seconds=time.monotonic()-t,error=str(e)))
            print("FAIL",name,str(e),flush=True);raise
        finally:write_json(destination,report)
    try:
        state=check("live telemetry",lambda:client.command("status",timeout=5))
        client.wait(2000)
        observed=client.command("status",timeout=5)
        ref=dict(reference_override) if reference_override else observed
        write_json(reference_path,ref)
        places=check("destination catalog",client.catalog)
        known={(p["area"],p["start"]) for p in places}
        if any(tuple(visit) not in known for visit in extra_visits):
            raise RuntimeError("Requested extra destination absent from catalog")
        check("resource snapshot",lambda:client.snapshot("correctness-before"))
        print("REFERENCE",json.dumps(ref),flush=True)
        def clock():
            if ref["day_seconds"]<0 or ref["day_age_ms"]>1000:raise RuntimeError("Clock hook missing or stale")
            target=(ref["day_seconds"]+120)%86400
            answer=client.command("day",target,timeout=5)
            delta=(answer["day_seconds"]-target+43200)%86400-43200
            if abs(delta)>6:raise RuntimeError("Clock reset did not reach requested value")
            client.wait(250);later=client.command("status",timeout=5)
            advanced=(later["day_seconds"]-answer["day_seconds"])%86400
            if not 1<=advanced<=120:raise RuntimeError("Clock did not resume normal progression")
            return dict(applied=answer,after=later)
        check("clock reset and progression",clock)
        nearby=[p for p in places if p["area"]==ref["area"] and p["has_xyz"]=="1"]
        nearby.sort(key=lambda p:distance([float(p[k]) for k in ("x","y","z")],ref["player"]))
        write_json(client.root/"return-candidates.json",nearby[:8])
        if not nearby or distance([float(nearby[0][k]) for k in ("x","y","z")],ref["player"])>30:
            raise RuntimeError("No nearby return entrance; retain catalog for choosing a safe route")
        field=next((p for p in places if p["area"]=="HyruleField_Child" and p["start"]=="HyruleField_FrontOfLostWoodBridge"),None)
        if not field:raise RuntimeError("Previously verified Field destination absent from catalog")
        check("outward area transition",lambda:client.command("warp",field["area"],field["start"],timeout=40))
        check("arrival settling and camera input",lambda:client.command("pad",0,0,16000,0,0,1000,timeout=6))
        check("visited-area resource snapshot",lambda:client.snapshot("correctness-field"))
        if transition_settle_ms:
            check("settle before next transition",lambda:client.wait(transition_settle_ms))
        for index,(area,start) in enumerate(extra_visits,1):
            check(f"extra transition {index}: {area}",lambda:client.command("warp",area,start,timeout=40))
            check(f"extra camera input {index}",lambda:client.command("pad",0,0,16000,0,0,1000,timeout=6))
            check(f"extra resource snapshot {index}",lambda:client.snapshot(f"extra-{index}"))
            if transition_settle_ms:
                check(f"extra settling {index}",lambda:client.wait(transition_settle_ms))
        back=nearby[0]
        check("return to Kakariko",lambda:client.command("warp",back["area"],back["start"],timeout=40))
        client.wait(1000)
        def align():
            answer=client.command("align",*ref["player"],*ref["camera"],*ref["forward"],timeout=35)
            errors=alignment_errors(answer,ref)
            if errors:raise RuntimeError(str(errors))
            return answer
        check("normal-camera and player alignment",align)
        check("restore benchmark clock",lambda:client.command("day",(ref["day_seconds"]-240)%86400,timeout=5))
        measured=check("timed walk and full camera turn",lambda:client.command("measure","correctness",ref["day_seconds"],timeout=35))
        client.wait(2000)
        report["route_file"]=f"control/route-{measured['id']}.tsv"
        check("final resource snapshot",lambda:client.snapshot("correctness-after"))
        report["complete"]=True
    finally:write_json(destination,report)

def main():
    root=session.RUNS/"correctness-01"
    if not root.exists():root=session.prepare("correctness-01")
    elif json.loads((root/"session.json").read_text()).get("pid"):
        raise RuntimeError("This correctness session has already launched; do not repeat it implicitly")
    print("PREPARED",root,flush=True)
    session.calibrate=checks
    args=SimpleNamespace(condition="calibrate",reference=root/"reference.json",max_wall_seconds=180)
    session.launch(root,args)

if __name__=="__main__":main()
