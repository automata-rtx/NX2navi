"""Independently rescore closed match attempts. Write qualified and provisional summaries separately."""
import argparse
from bisect import bisect_right
from copy import deepcopy
import csv
import gzip
import json
import math
from pathlib import Path
import re
from statistics import median, quantiles
from datetime import datetime

from match_score import HERE, END, PIN, SAVES, fixture, validate_inputs, sha, offline, nx_score, fork_score, need,read_csv
from match_stutter import inspect_stutter
from compact_warmups import phase

METRICS=("average_fps","median_fps","p5_low_fps","p1_low_fps")
STREAMS=("application","successful_host_call")
RUNS=HERE/"runs"
CANDIDATE="f295e2c65873af352b7e33d803021ac15d95fb5fde9bc0573658f29de8697ea7"
AUDITS={}


def read_json(path):
    return json.loads(path.read_bytes())


def read_log(folder):
    with gzip.open(folder/"game.log.gz","rt",encoding="utf-8",errors="replace") as f:
        return f.read()


def path_samples(engine,folder,log,metrics):
    if engine=="fork":
        lower,upper=metrics["first_present"],metrics["last_present"]
        return [[float(r[k]) for k in ("x","y","z")] for r in read_csv(folder/"app.csv")
                if lower<=int(r["frame"])<=upper]
    from match_score import movement_log
    log=movement_log(log)
    points=[]
    started=ended=False
    latest=None
    for line in log.splitlines():
        if "route cadence marker: movement-start " in line:
            started=True
            if latest is not None: points.append(latest)
        elif "route cadence marker: movement-end " in line:
            ended=True
        elif m:=re.search(r'debug: tick \d+: p = .*?; player ([-\d.]+) ([-\d.]+) ([-\d.]+)',line):
            latest=list(map(float,m.groups()))
            if started:
                points.append(latest)
                if ended: break
    return points


def shape(points):
    lengths=[0.0]
    for a,b in zip(points,points[1:]): lengths.append(lengths[-1]+math.dist(a,b))
    need(lengths[-1]>0,"no movement in route coordinate trace")
    def at(f):
        distance=f*lengths[-1]
        i=bisect_right(lengths,distance)-1
        if i+1>=len(lengths): return points[-1]
        t=(distance-lengths[i])/(lengths[i+1]-lengths[i])
        return [a+(b-a)*t for a,b in zip(points[i],points[i+1])]
    return dict(samples=len(points),path_length_m=lengths[-1],waypoints=[at(i/20) for i in range(21)],
                largest_checkpoint_spacing_m=max(b-a for a,b in zip(lengths,lengths[1:])))


def pair_routes(attempts):
    pairs=[]
    eligible = [r for r in attempts if r["streams"] and r["status"] in ("measured_pending_review","qualified")]
    for scene in END:
        native=[r for r in eligible if r["scene"]==scene and r["engine"]=="nx"]
        forks=[r for r in eligible if r["scene"]==scene and r["engine"]=="fork"]
        for left in native:
            for right in forks:
                nx,fork=[r["details"]["path_shape"] for r in (left,right)]
                distances=[math.dist(a,b) for a,b in zip(nx["waypoints"],fork["waypoints"])]
                # NX logs sparse coordinates rounded to one decimal. Permit one measured sample
                # gap from each trace plus coordinate rounding. Keep failed pairs out of comparisons.
                envelope=nx["largest_checkpoint_spacing_m"]+fork["largest_checkpoint_spacing_m"]+0.1*math.sqrt(3)
                acceptable=max(distances)<=envelope and abs(nx["path_length_m"]-fork["path_length_m"])<=2*envelope
                row=dict(nx_attempt=left["attempt"],fork_attempt=right["attempt"],scene=scene,position_paths_consistent=acceptable,
                         entry_views_accepted=all(r["details"].get("entry_visual_review",{}).get("passed") for r in (left,right)),
                         maximum_separation_m=max(distances),median_separation_m=median(distances),endpoint_separation_m=distances[-1],
                         combined_checkpoint_spacing_and_rounding_m=envelope,nx_length_m=nx["path_length_m"],
                         fork_length_m=fork["path_length_m"],normalized_arc_samples=21,
                         note="Spatial path comparison; NX samples bracket movement markers. Camera orientation and mid-route phase are separate.")
                pairs.append(row)
                for r in (left,right): r["details"].setdefault("paired_position_checks",[]).append(row)
        for attempt in native+forks:
            checks=attempt["details"].get("paired_position_checks",[])
            if checks and not any(r["position_paths_consistent"] for r in checks):
                attempt["status"]="route_mismatch"
                attempt["unverified"].append("All measured partners diverge beyond the observed coordinate sampling gaps")
                attempt["streams"]=[]
            elif any(row["position_paths_consistent"] and row["entry_views_accepted"] for row in checks):
                proof=attempt["details"]
                if (proof["compilation_stutter"]["state"]=="no_observed_compile_linked_hitch" and
                        all(proof["graphics"].get(k) for k in ("device","output","immediate","quality_K","filtering_16x","before_bloom")) and
                        not any(x in attempt["unverified"] for x in
                        ("staged settings differ from current matched INI","starting position differs from reference"))):
                    attempt["status"]="qualified"
                    attempt["unverified"]=[x for x in attempt["unverified"] if x!="camera and endpoint review"]
                    attempt["unverified"].append("in-motion camera orientation not independently recorded on both builds")
    return pairs


def audit(folder, *, formal_binary=None, formal_warmups=()):
    data=read_json(folder/"run.json")
    scene,engine=data["scene"],data["engine"]
    binary=data["exe_sha256"]
    renderer=data.get("renderer_sha256","")
    fixture_receipt=validate_inputs(scene)
    errors=[]
    pending=[]
    log=read_log(folder)
    warm_lines=[l for l in log.splitlines() if "library reuse: terminal" in l or "benchmark read-only program cache:" in l]
    warm_state="unverified"
    if engine=="nx" and (m:=re.search(r"library reuse: terminal ([\w-]+)",log)):
        warm_state=m[1]
    if engine=="fork" and "benchmark read-only program cache: ready=1" in log:
        warm_state="read-only program cache available; pipeline warmth unverified"
    checks=[
        (data.get("exit_code")==0, f"exit {data.get('exit_code')}"),
        (data.get("timing_scored") is True,"measurement incomplete"),
        (data.get("personal_profiles_and_settings_unchanged") is True,"personal state check failed"),
        (data.get("protected_fixtures_verified_after") is True,"protected inputs unverified"),
        (data.get("route_sha256")==fixture_receipt["route_sha256"],"wrong input script"),
        (data.get("save_sha256")==fixture_receipt["input_save_sha256"],"wrong save payload"),
    ]
    errors.extend(s for ok,s in checks if not ok)
    if data.get("overlapping_processes"):
        if "process_samples_with_competition" in data:
            errors.append("competition observed in movement window")
        else:
            pending.append("legacy process samples cover the whole process; movement overlap unverified")
    if data.get("error"):
        errors.append(data["error"])
    errors.extend(l for l in log.splitlines() if l.startswith("FATAL:"))
    samples=[]
    details={"cache_state":warm_state,"cache_log":warm_lines,"route":data.get("position_review"),"graphics":{}}
    start_time=(data.get("desktop") or {}).get("visible_at")
    details["startup_cache_strict_sample_reused"]=warm_state=="sample-reused"
    prior=[]
    if start_time:
        start=datetime.fromisoformat(start_time).timestamp()
        for receipt in RUNS.glob(f"*/{engine}-{scene}/warmup.json"):
            if phase(receipt.parent.parent.name,scene)!="warmup": continue
            warm=read_json(receipt)
            if warm["completed_movement"] and warm["executable_sha256"]==binary and receipt.stat().st_mtime<=start:
                prior.append(warm["attempt"])
    details["completed_route_warmups_before_start"]=prior
    if formal_binary is not None:
        if binary != formal_binary or data.get("formal_attempt") != folder.parent.name:
            errors.append("formal run identity changed")
        details["completed_route_warmups_before_start"] = list(formal_warmups)
        if folder.parent.name.startswith("scored-") and len(formal_warmups) != 3:
            errors.append("three sealed formal warm-ups required before scoring")
    elif len(prior)<3: errors.append("fewer than three completed matching route warm-ups before scoring")
    if engine=="fork":
        probes=data.get("foreground_movement_samples",0)
        misses=data.get("foreground_movement_misses")
        details["foreground"]=dict(verified_window=data.get("verified_foreground"),movement_polls=probes,misses=misses)
        if not data.get("verified_foreground") or probes<1 or misses!=0:
            errors.append("movement foreground checks missing or failed")
    if engine=="nx":
        needs={"device":r"vk: using gpu \d+: NVIDIA GeForce RTX 5090",
               "output":r"gfx: window 3440x1440.*swapchain 3440x1440",
               "immediate":r"gfx: present mode immediate","unlimited":r"frame rate: unlimited",
               "quality_K":r"DLSS feature created at (?:229[0-9]|230[0-9])x960 -> 3440x1440, quality value 2, preset K",
               "filtering_16x":r"anisotropic filtering: 16x","before_bloom":r"before bloom on [1-9]\d* of [1-9]\d* reconstructed"}
    else:
        needs={"device":r"vk: NVIDIA GeForce RTX 5090, Vulkan [\d.]+","output":r"vk: swapchain 3440x1440",
               "immediate":r"vk: swapchain 3440x1440[^\n]*immediate",
               "uncapped":r"vi: frame rate uncapped",
               "quality_K":r"DLSS: feature \d+ made[^\n]*: (?:229[0-9]|230[0-9])x960 [^\n]*-> 3440x1440, mode 2, preset K",
               "filtering_16x":r"sampler anisotropy: the game asks for 16 \(min filter \d+, mip filter [^;]+; RX_VK_ANISO=(?:0|16)\)",
               "before_bloom":r"(?:DLSS[^\n]*before the game's bloom and tone mapping|upscaler: program [0-9a-f]+ draws into the scene after the engine drew before the bloom)"}
    for key,pattern in needs.items():
        match=re.search(pattern,log,re.I)
        details["graphics"][key]=match[0] if match else None
        if not match:
            pending.append(f"runtime {key}")
    settings=HERE/"settings"/("nx2navi.ini" if engine=="nx" else "triforce_options.ini")
    if data.get("settings_sha256")!=sha(settings):
        pending.append("staged settings differ from current matched INI")
    if not errors:
        try:
            metrics=nx_score(scene,log,folder/"cadence.bin.gz") if engine=="nx" else fork_score(scene,folder)
            for stream in STREAMS:
                d=metrics["fps_distributions"][stream]
                for key in METRICS:
                    prior=data["metrics"]["fps_distributions"][stream][key]
                    need(math.isclose(prior,d[key],abs_tol=1e-9,rel_tol=1e-12),f"{stream} {key} differs on replay")
                samples.append(dict(stream=stream,frames=d["frames"],**{k:d[k] for k in METRICS}))
            details["host_missing_ids"]=len(metrics["missed_app_ids"])
            details["path_shape"]=shape(path_samples(engine,folder,log,metrics))
            details["compilation_stutter"]=inspect_stutter(scene,engine,folder,log,metrics)
            if details["compilation_stutter"]["state"].startswith("unresolved_"):
                pending.append("incomplete per-frame coverage or ambiguous overlapping shader/pipeline waits")
            details["host_failed_ids"]=len(metrics["failed_host_ids"])
            if engine=="fork":
                details.update(held=metrics["held_successes"],scope_sizes=metrics["successful_swapchain_sizes"])
                if set(metrics["successful_swapchain_sizes"])!={"3440x1440"}:
                    errors.append("actual movement-scope swapchain is not exclusively 3440x1440")
            receipts=(HERE/"replay-candidate/build.json",HERE/"replay-suite/build.json")
            known_replay=(folder.parent.name.startswith("scored-replay-"+binary[:10]+"-") and
                          any(p.is_file() and binary==read_json(p)["sha256"] for p in receipts))
            if engine=="nx" and binary not in (PIN,CANDIDATE,formal_binary) and not known_replay:
                errors.append("unrecognized NX executable")
            if data.get("position_review",{}).get("spawn_difference_m",999)>0.2:
                pending.append("starting position differs from reference")
            pending.extend(["camera and endpoint review","effective frame-generation and driver settings"])
            if warm_state!="sample-reused":
                pending.append("global startup pipeline residency unconfirmed")
        except (ValueError,KeyError,OSError,RuntimeError,StopIteration,IndexError,ZeroDivisionError) as error:
            errors.append(f"raw trace verification failed: {error!r}")
            samples=[]
    status="invalid" if errors else "measured_pending_review"
    review=folder/"review.json"
    if review.exists():
        verdict=read_json(review)
        need(verdict.get("run_sha256")==sha(folder/"run.json"),"review refers to different run receipt")
        if verdict["status"]=="excluded":
            status="invalid"
            errors.append(verdict["reason"])
        elif verdict["status"]=="qualified" and not errors:
            need(verdict.get("evidence"),"Missing qualification evidence")
            status="qualified"
            details["qualification"]=verdict
    visual=folder/"visual-review.json"
    if visual.exists():
        verdict=read_json(visual)
        need(verdict["run_sha256"]==sha(folder/"run.json"),"Entry review refers to a different receipt")
        details["entry_visual_review"]=verdict
        if not verdict["passed"]:
            status="visual_rejected"
            errors.append(verdict["evidence"])
    if details.get("compilation_stutter",{}).get("observed_count",0):
        status="excluded_compile_stutter"
        gate=details["compilation_stutter"]
        if gate.get("strongest_evidence"):
            errors.append("material synchronous shader/pipeline wait on a scored hitch")
        if gate.get("held_delivery_hitches"):
            errors.append("renderer withheld a presentation for pending shader/pipeline draws during a scored hitch")
    elif not errors and details.get("compilation_stutter",{}).get("state","").startswith("unresolved_"):
        status="unresolved_compile_attribution"
    if (folder/"excluded.txt").is_file():
        status="operator_excluded"
        errors.append((folder/"excluded.txt").read_text(encoding="utf-8-sig").strip())
    if status in ("excluded_compile_stutter","operator_excluded","warmup_only","visual_rejected","unresolved_compile_attribution","invalid"):
        samples=[]
    return dict(attempt=folder.parent.name,phase="scored",scene=scene,engine=engine,exe_sha256=binary,renderer_sha256=renderer,status=status,errors=errors,
                unverified=pending,details=details,streams=samples)


def write_csv(path,fields,rows):
    with path.open("w",encoding="utf-8",newline="") as target:
        writer=csv.DictWriter(target,fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)


def closed_audit(folder):
    # A supervisor refreshes this process as receipts close. Re-score only a newly closed
    # or changed receipt; the first score reads and verifies the raw archives.
    files=sorted(p for p in folder.iterdir() if p.is_file() and p.suffix in (".gz",".json",".txt"))
    files+=list((HERE/"settings").glob("*.ini"))
    files+=list(RUNS.glob("*/"+folder.name+"/warmup.json"))
    signature=tuple((str(p),p.stat().st_size,p.stat().st_mtime_ns) for p in files)
    if folder not in AUDITS or AUDITS[folder][0]!=signature:
        AUDITS[folder]=(signature,audit(folder))
    return deepcopy(AUDITS[folder][1])


def write_report(path,attempts,rows,summary):
    names={"application":"Application returns","successful_host_call":"Vulkan returns","nx":"2NX2Navi","fork":"TriforceFork",
           "field":"Hyrule Field","kokiri":"Kokiri Forest"}
    def fmt(values):
        return " | ".join(f"{values[k]:.2f}" if values[k] is not None else "—" for k in METRICS)
    lines=["# Matched route measurements","",
           "The timed interval covers movement from world second 5 through second 20 in Kokiri Forest or second 70 in Hyrule Field. Vulkan returns measure successful present calls. Actual display scan-out is outside the recorder's scope.","",
           "## Per-run results","",
           "| Attempt | Build | Route | Stream | Frames | Average FPS | Median FPS | 5% low | 1% low | Qualification |",
           "|---|---|---|---|---:|---:|---:|---:|---:|---|"]
    for row in rows:
        lines.append(f"| {row['attempt']} | {names[row['engine']]} {row['exe_sha256'][:8]} | {names[row['scene']]} | {names[row['stream']]} | {row['frames']} | {fmt(row)} | {row['status'].replace('_',' ')} |")
    if not rows:
        lines.extend(["","No scored repetition has reportable movement intervals yet."])
    for population,title in (("all_measured","Medians across measured runs"),("qualified","Medians across qualified runs")):
        lines.extend(["",f"## {title}","",
                      "| Build | Route | Stream | Runs / requested | Average FPS | Median FPS | 5% low | 1% low |",
                      "|---|---|---|---:|---:|---:|---:|---:|"])
        for row in summary:
            if row["population"]==population:
                lines.append(f"| {names[row['engine']]} {row['exe_sha256'][:8]} | {names[row['scene']]} | {names[row['stream']]} | {row['runs']} / {row['expected']} | {fmt(row)} |")
    lines.extend(["","## Qualification",""])
    for a in attempts:
        detail=" · ".join(a["errors"] or a["unverified"])
        lines.append(f"- **{a['attempt']} · {names[a['engine']]} · {names[a['scene']]}**. {a['status'].replace('_',' ')}. {detail}")
    lines.extend(["","Average FPS is frame count divided by elapsed time. Median FPS, 5% low and 1% low use the reciprocals of linearly interpolated P50, P95 and P99 frame intervals. Group medians give each run equal weight. The CSV summary includes observed ranges.",""])
    path.write_text("\n".join(lines),encoding="utf-8")


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--pattern",action="append",help="Attempt-directory glob; default includes every attempt")
    p.add_argument("--out",type=Path,default=HERE/"comparison")
    p.add_argument("--expected",type=int,default=3)
    args=p.parse_args()
    roots=sorted({path for pattern in args.pattern or ["*"] for path in RUNS.glob(pattern) if path.is_dir()})
    attempts=[]
    for root in roots:
        for folder in sorted(p for p in root.iterdir() if p.is_dir()):
            parts=folder.name.split("-",1)
            if len(parts)==2 and parts[0] in ("nx","fork") and parts[1] in END:
                role=phase(root.name,parts[1])
                if role=="discarded": continue
                if role=="scored" and (folder/"run.json").is_file():
                    attempts.append(closed_audit(folder))
                    continue
                if role=="warmup" and (folder/"warmup.json").is_file():
                    v=read_json(folder/"warmup.json")
                    attempts.append(dict(attempt=root.name,phase=role,engine=parts[0],scene=parts[1],
                                         status="warmup_only" if v["completed_movement"] else "incomplete_warmup",
                                         errors=[],unverified=[],streams=[],details={"compact_warmup":v}))
                    continue
                if role=="warmup" and (folder/"run.json").is_file():
                    v=read_json(folder/"run.json")
                    if v.get("error") or v.get("exit_code")!=0 or not v.get("timing_scored"):
                        attempts.append(dict(attempt=root.name,phase=role,engine=parts[0],scene=parts[1],
                                      status="incomplete_warmup",errors=[v.get("error") or f"exit {v.get('exit_code')}"],
                                      unverified=[],streams=[],details={"original_receipt_sha256":sha(folder/"run.json")}))
                        continue
                excluded=(folder/"excluded.txt").is_file()
                attempts.append(dict(attempt=root.name,phase=role,engine=parts[0],scene=parts[1],status="unfinished",
                                     errors=[(folder/"excluded.txt").read_text(encoding="utf-8-sig").strip()] if excluded else [],
                                     unverified=["No closed attempt receipt"],streams=[],details={}))
    pairs=pair_routes(attempts)
    rows=[dict(attempt=r["attempt"],scene=r["scene"],engine=r["engine"],exe_sha256=r["exe_sha256"],
               renderer_sha256=r["renderer_sha256"],status=r["status"],**stream)
          for r in attempts for stream in r["streams"]]
    summary=[]
    for population in ("all_measured","qualified"):
        for engine,binary,renderer in sorted({(r["engine"],r["exe_sha256"],r["renderer_sha256"]) for r in attempts if "exe_sha256" in r}):
            for scene in END:
                for stream in STREAMS:
                    group=[r for r in rows if (r["scene"],r["engine"],r["stream"],r["exe_sha256"],r["renderer_sha256"])==(scene,engine,stream,binary,renderer) and
                           r["status"] in ("measured_pending_review","qualified") and (population!="qualified" or r["status"]=="qualified")]
                    entry=dict(population=population,scene=scene,engine=engine,exe_sha256=binary,renderer_sha256=renderer,stream=stream,runs=len(group),
                               expected=args.expected,missing=max(0,args.expected-len(group)))
                    for metric in METRICS:
                        values=[r[metric] for r in group]
                        entry.update({metric:median(values) if values else None,metric+"_min":min(values) if values else None,
                                      metric+"_max":max(values) if values else None})
                    summary.append(entry)
    args.out.mkdir(parents=True,exist_ok=True)
    write_csv(args.out/"per-run.csv",["attempt","scene","engine","exe_sha256","renderer_sha256","status","stream","frames",*METRICS],rows)
    summary_fields=["population","scene","engine","exe_sha256","renderer_sha256","stream","runs","expected","missing",
                    *(name+suffix for name in METRICS for suffix in ("","_min","_max"))]
    write_csv(args.out/"summary.csv",summary_fields,summary)
    progress=[]
    for engine in ("nx","fork"):
        for scene in END:
            group=[r for r in attempts if (r["engine"],r["scene"])==(engine,scene)]
            progress.append(dict(engine=engine,scene=scene,requested_warmups=3,
                       completed_warmups=sum(r["phase"]=="warmup" and r["status"]=="warmup_only" for r in group),
                       requested_clean_scored_runs=args.expected,
                       qualified_clean_scored_runs=sum(r["phase"]=="scored" and r["status"]=="qualified" for r in group)))
    write_csv(args.out/"run-counts.csv",list(progress[0]),progress)
    write_report(args.out/"results.md",attempts,rows,summary)
    (args.out/"route-pairs.json").write_text(json.dumps(pairs,indent=2))
    (args.out/"qualification.json").write_text(json.dumps(dict(attempts=attempts,scope="Movement starts at five world seconds. Application returns and successful Vulkan-call returns are scored independently. Each low is the reciprocal of the linearly interpolated frame-time percentile. Summary rows are medians of per-run values. The all_measured group includes pending-review attempts."),indent=2))
    print(json.dumps([dict(attempt=r["attempt"],engine=r["engine"],scene=r["scene"],status=r["status"],errors=r["errors"]) for r in attempts],indent=2))

if __name__=="__main__":
    main()
