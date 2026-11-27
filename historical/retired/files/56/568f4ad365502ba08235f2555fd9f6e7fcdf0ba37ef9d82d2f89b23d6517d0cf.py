"""Audit diagnostic route windows; reject missing evidence instead of scoring a partial route."""
from pathlib import Path
import argparse, csv, gzip, json, math, re, statistics
from control import alignment_errors, angle, distance, write_json

def read(path):
    path=Path(path)
    if path.exists(): return path.read_text(errors="replace")
    return gzip.open(str(path)+".gz","rt",errors="replace").read()

def table(path):
    return list(csv.DictReader((l for l in read(path).splitlines() if not l.startswith("#")),delimiter="\t"))

def percentile(values,p):
    v=sorted(values);x=(len(v)-1)*p;i=int(x)
    return v[i]+(v[min(i+1,len(v)-1)]-v[i])*(x-i)

def stats(rows):
    values=[float(r["interval_ms"]) for r in rows]
    if not values or min(values)<=0: raise ValueError("Missing or nonpositive frame timing")
    out=dict(frames=len(values), seconds=sum(values)/1000, average_fps=1000/statistics.mean(values),
        median_fps=1000/percentile(values,.5), low5_fps=1000/percentile(values,.95),
        low1_fps=1000/percentile(values,.99), low01_fps=1000/percentile(values,.999), worst_ms=max(values))
    for k in ["fence_ms","pipe_ms","tex_ms","draws","passes","submits","tex_new","tex_up","tex_reup"]:
        out[k+"_per_frame"]=statistics.mean(float(r[k]) for r in rows)
    return out

MARK=re.compile(r"area-diag: id (\d+) tag (\S+) (\S+) frame (\d+) world_us (\d+) qpc_ns (\d+)")

def audit(root):
    root=Path(root);condition=json.loads((root/"condition.json").read_text());meta=json.loads((root/"session.json").read_text())
    errors=[];out=dict(session=str(root),condition=condition["condition"],accepted=False,route_integrity_passed=False,errors=errors)
    reason=meta.get('menu_gate',{}).get('reason','')
    terminal=re.search(r'library reuse: terminal ([a-z-]+)',reason or '')
    out['startup_terminal_status']=terminal.group(1) if terminal else 'not-reported'
    out['comparable_fully_warm']=out['startup_terminal_status']=='sample-reused' and not meta.get('overlaps')
    if (root/"excluded.txt").exists():errors.append((root/"excluded.txt").read_text().strip())
    out["identity"]=dict(exe_hash=meta["stage"]["exe_hash"],dll_hashes=meta["stage"]["dll_hashes"],
        save_hashes=meta["save_hashes"],ini=meta["ini"],
        settings={k:meta.get("settings",{}).get(k) for k in ("DLSS","TAA","FRAMEGEN","FRAMEGEN_MULTIPLIER","FPS_LIMIT","REPLAY_ASYNC","INPUT")},
        reference={k:condition["reference"][k] for k in ("area","player","camera","forward","day_seconds")})
    if meta.get("exit_code") != 0: errors.append("Game has not closed normally")
    if meta.get("error") or condition.get("error"): errors.append("Controller/launcher failure")
    if meta.get("overlaps"): errors.append("Overlapping game/build process")
    if meta.get("monitor_errors"): errors.append("Process monitoring failed")
    if meta.get("compression_errors"): errors.append("Compression failed; preserve raw evidence")
    if meta.get("cleanup_error") or meta.get("cleanup_pending"): errors.append("Temporary artifact cleanup incomplete")
    settings=meta.get("settings",{})
    expected=dict(DLSS="performance", TAA="dlss",FRAMEGEN="off",FRAMEGEN_MULTIPLIER="2",FPS_LIMIT="unlimited",REPLAY_ASYNC="0",INPUT="none")
    if any(settings.get(k)!=v for k,v in expected.items()): errors.append("Wrong requested settings")
    if "route_file" not in condition:
        errors.append("Route did not complete");write_json(root/"analysis.json",out);return out
    log=read(root/"game.log");lines=log.splitlines();marks={};line_numbers={}
    ident=condition["measurement"]["id"]
    for i,line in enumerate(lines):
        m=MARK.search(line)
        if m and int(m[1])==ident:
            marks[m[3]]=dict(frame=int(m[4]),world_us=int(m[5]),qpc_ns=int(m[6]));line_numbers[m[3]]=i
    names=["movement-start","walk-end","turn-start","movement-end"]
    if any(n not in marks for n in names):
        errors.append("Missing route markers");write_json(root/"analysis.json",out);return out
    out["markers"]=marks
    first,last=marks[names[0]]["frame"],marks[names[-1]]["frame"]
    if not all(marks[a]["frame"]<marks[b]["frame"] for a,b in zip(names,names[1:])): errors.append("Invalid marker order")
    focus=False
    for i,line in enumerate(lines[:line_numbers["movement-end"]+1]):
        if "window gained the focus" in line:focus=True
        if "window lost the focus" in line:focus=False
        if line_numbers["movement-start"]<=i and not focus:
            errors.append("Game not focused throughout scored route");break
    if re.search(r"VK_ERROR_DEVICE_LOST|FATAL:|EXCEPTION_ACCESS_VIOLATION",log):errors.append("Fatal/device-lost diagnostic")
    fg=[]
    for m in re.finditer(r"dlssg: through game frame (\d+):.*?latest (\d+) frames/present, status (\d+)",log):
        if first<int(m[1])<=last: fg.append((int(m[2]),int(m[3])))
    if "DLSS Frame Generation on the swapchain" in log: errors.append("Unexpected active frame generation")
    if "1720x720 -> 3440x1440" not in log or "present mode immediate" not in log: errors.append("Wrong actual resolution/presentation")
    build=json.loads((root/'build.json').read_text())
    if f"version: 2NX2Navi {build['version']}, game " not in log: errors.append("Wrong actual build version")
    if meta.get("menu_gate",{}).get("reason")!="library reuse: terminal sample-reused": errors.append("Not a fully warmed pipeline reuse launch")
    frames={}
    for folder in sorted((root/"timing").iterdir()):
        p=folder/"frames.tsv"
        if p.exists() or p.with_suffix(".tsv.gz").exists():
            for r in table(p): frames[int(r["frame"])]=r
    missing=[f for f in range(first+1,last+1) if f not in frames]
    if missing:errors.append(f"Missing {len(missing)} scored frames")
    else:
        out["whole"]=stats([frames[f] for f in range(first+1,last+1)])
        out["walk"]=stats([frames[f] for f in range(first+1,marks["walk-end"]["frame"]+1)])
        if first in frames:
            start_ms=float(frames[first]["t_ms"])
            out["opening10"]=stats([r for f,r in frames.items() if first<f<=last and float(r["t_ms"])<=start_ms+10000])
        else:errors.append("Missing boundary frame for opening window")
    samples=table(root/condition["route_file"])
    if not samples:errors.append("No route position samples")
    else:
        sample_ids={int(s["frame"]) for s in samples if first<=int(s["frame"])<=last}
        if len(sample_ids)<.95*(last-first):errors.append("Insufficient route position coverage")
        def vector(r,keys):return [float(r[k]) for k in keys]
        s=samples[0];ref=condition["reference"]
        state=dict(area=condition["aligned"]["area"],player=vector(s,("px","py","pz")),camera=vector(s,("cx","cy","cz")),
            forward=vector(s,("fx","fy","fz")),camera_age_ms=0,day_age_ms=0)
        errors.extend(alignment_errors(state,ref))
        delta=(int(s["day"])-ref["day_seconds"]+43200)%86400-43200
        if not 0<=delta<=6:errors.append("Time-of-day start mismatch")
        out["start_day_delta_seconds"]=delta
        out["turn_degrees"]=condition["measurement"]["turn_degrees"]
        if not -368<=out["turn_degrees"]<=-350:errors.append("Rotation is not one full clockwise turn")
        # Preserve positions at half-second game-time intervals for cross-condition route auditing.
        trajectory={};origin=marks["movement-start"]["world_us"]
        for s in samples:
            if int(s["phase"])==0:
                b=int((int(s["world_us"])-origin)/500000)
                trajectory.setdefault(str(b),dict(player=vector(s,("px","py","pz")),camera=vector(s,("cx","cy","cz")),forward=vector(s,("fx","fy","fz"))))
        out["trajectory"]=trajectory
    delivery=table(root/"delivery.tsv")
    scored=[r for r in delivery if first<int(r["frame"])<=last]
    if len(scored)!=last-first or any(r.get("shown")!="1" for r in scored):errors.append("Host present missing/unsuccessful")
    if scored:
        out["present_queue_age_ms"]=statistics.mean((int(r["flip_end_ns"])-int(r["queued_ns"]))/1e6 for r in scored)
    # Select one dump that spans the scored route; never double count overlapping event rings.
    event_rows=None
    for folder in sorted((root/"timing").iterdir()):
        p=folder/"events.tsv"
        if not p.exists() and not p.with_suffix(".tsv.gz").exists():continue
        contents=read(p);bounds=re.search(r"frames (\d+)-(\d+)",contents)
        candidate=list(csv.DictReader((l for l in contents.splitlines() if not l.startswith("#")),delimiter="\t"))
        if bounds and int(bounds[1])<=first and int(bounds[2])>=last:
            if candidate and int(candidate[0]["frame"])<=first:
                event_rows=[r for r in candidate if first<int(r["frame"])<=last];break
    if event_rows is None:errors.append("Texture-event ring does not cover scored route")
    else:
        counts={};reasons={};upload_us=0
        for r in event_rows:
            counts[r["event"]]=counts.get(r["event"],0)+1
            if r["event"]=="drop":reasons[r["detail"]]=reasons.get(r["detail"],0)+1
            upload_us+=int(r["us"])
        out["textures"]=dict(events=counts,drop_reasons=reasons,upload_cpu_ms=upload_us/1000)
    out["accepted"]=not errors
    out["route_integrity_passed"]=not [e for e in errors if e!="Not a fully warmed pipeline reuse launch"]
    out["note"]="Lows use reciprocal frame-time percentiles. This is diagnostic overhead, not a retail performance claim."
    write_json(root/"analysis.json",out);return out

def compare(before,after):
    if not before["accepted"] or not after["accepted"]:raise ValueError("Only accepted complete routes can be compared")
    issues=[];deviations=[]
    ia=dict(before.get("identity",{})); ib=dict(after.get("identity",{}))
    ia.pop("exe_hash",None); ib.pop("exe_hash",None)
    if ia!=ib:issues.append("Settings, dependencies, save or reference differs")
    for key,a in before["trajectory"].items():
        b=after["trajectory"].get(key)
        if not b:issues.append("Missing trajectory bin "+key);continue
        d=dict(bin=key,player_m=distance(a["player"],b["player"]),camera_m=distance(a["camera"],b["camera"]),degrees=angle(a["forward"],b["forward"]))
        deviations.append(d)
        if d["player_m"]>.75 or d["camera_m"]>1.25 or d["degrees"]>2:issues.append("Route differs at bin "+key)
    result=dict(comparable=not issues,issues=issues,trajectory_deviations=deviations)
    if not issues:
        for window in ("whole","walk","opening10"):
            result[window]={k:dict(before=before[window][k],after=after[window][k],percent=(after[window][k]/before[window][k]-1)*100)
                for k in ("average_fps","median_fps","low5_fps","low1_fps","low01_fps")}
    return result

def main():
    ap=argparse.ArgumentParser(description=__doc__);ap.add_argument("session",type=Path);ap.add_argument("--compare",type=Path)
    a=ap.parse_args();result=audit(a.session)
    if a.compare:
        result=compare(audit(a.compare),result);write_json(a.session/"comparison.json",result)
    print(json.dumps({k:v for k,v in result.items() if k not in ("trajectory","trajectory_deviations")},indent=2))
    if not result.get("accepted",result.get("comparable",False)):raise SystemExit(1)

if __name__=="__main__":main()
