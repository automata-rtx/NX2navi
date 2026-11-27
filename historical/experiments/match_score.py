"""Protected two-game route preflight, shared scoring and offline reproduction."""
from pathlib import Path
import argparse
from bisect import bisect_right
from collections import Counter
import csv
import gzip
import hashlib
import json
import math
import re
import runpy
import shutil
import struct
from types import SimpleNamespace
import sys

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[1]
WT = PROJECT / ".worktrees/resource-path"
STOCK = WT / "build/resource-core-hybrid-player-partial-prefix"
SAVES = PROJECT / "build/benchmark-saves"
PIN = "43768105e587c3eaab57a121fe4bc30ed71d1e97b6a5b184d839f0e37b4abc31"
FORK_UID = "5a3c9e1f0b7d24680000000000000001"
BUNDLE = runpy.run_path(str(STOCK / "offline/score_bundle.py"))
CAD = BUNDLE["CAD"]
WAITS = runpy.run_path(str(STOCK/"offline/score_waits.py"))
END = {"kokiri": 20, "field": 70}
sys.path.insert(0,str(PROJECT/"tools"))
from benchmark_suite import frame_metrics


def distribution(values):
    return frame_metrics([SimpleNamespace(interval_ns=x) for x in values])


def need(test, message):
    if not test:
        raise ValueError(message)


def sha(path):
    with path.open("rb") as handle:
        return hashlib.file_digest(handle, "sha256").hexdigest()


def inventory(root):
    return {p.relative_to(root).as_posix(): sha(p) for p in root.rglob("*") if p.is_file()}


def fixture(scene):
    return next((STOCK / "gameplay/basics").glob(scene + "-*-full-cadence-clean-stack"))


def validate_inputs(scene):
    root = fixture(scene)
    receipt = json.loads((root / "run.json").read_bytes())
    route = SAVES / (scene + "-route.txt")
    need(receipt["executable_sha256"] == PIN, "Reference binary changed")
    need(receipt["route_sha256"] == sha(route) == sha(root / "route.txt"), "Route script changed")
    need(receipt["input_save_sha256"] == inventory(SAVES / scene), "Save payload changed")
    need(receipt["account_uid_sha256"] == sha(SAVES / "account.uid"), "Reference UID changed")
    return receipt


def stage_profile(scene, engine, profile):
    receipt = validate_inputs(scene)
    profile.mkdir(parents=True, exist_ok=False)
    low, high = struct.unpack("<QQ", (SAVES / "account.uid").read_bytes())
    owner = FORK_UID if engine == "fork" else f"{high:016x}{low:016x}"
    if engine == "nx":
        shutil.copy2(SAVES / "account.uid", profile / "account.uid")
    slot = profile / "save" / owner
    shutil.copytree(SAVES / scene, slot)
    need(inventory(slot) == receipt["input_save_sha256"], "Staged payload differs")
    return slot


def movement_log(log):
    # The timed profiler emits the same marker at the same present using its segment format.
    return re.sub(r"segment: '(movement-(?:start|end))' starts at frame (\d+), world ",
                  r"route cadence marker: \1 frame=\2 world ", log)


def nx_score(scene, log, capture):
    marks = re.findall(r"route cadence marker: (movement-(?:start|end)) frame=(\d+)", movement_log(log))
    need([k for k,_ in marks] == ["movement-start", "movement-end"], "Missing or repeated route markers")
    need("overflow=0 complete=1" in log, "Incomplete application recording")
    first, last = [int(n) for _,n in marks]
    app, host, blob = BUNDLE["read_capture"](capture)
    scored, intervals = CAD["score"]([r[:12] for r in app], host, first, last)
    scored["fps_distributions"] = {name:distribution([end-start for start,end,frame in rows])
                                   for name,rows in zip(("application","successful_host_call"), intervals[1:3])}
    scored["stress_application"] = stress(scene, [(r[1],r[2]) for r in app])
    scoped = [r for r in app if first<=r[0]<=last]
    scored["route_qpc_bounds_ns"]=[scoped[0][1],scoped[-1][1]]
    need(re.search(r"route waits: attempted=\d+ stored=\d+ complete=1",log),"Wait recorder did not flush")
    waits=capture.with_name("waits.bin"+(".gz" if capture.suffix==".gz" else ""))
    waits_report=WAITS["score"](BUNDLE["read_bytes"](waits),scoped,host)
    work=Counter()
    extents=Counter()
    for row in scoped[1:]:
        work.update(dict(zip(BUNDLE["WORK"][:-2]+BUNDLE["EXTRA"]+BUNDLE["PRECISION"],row[12:-2])))
        width,height=row[-2:]
        if width and height: extents[f"{width}x{height}"]+=1
    count=CAD["HEADER"].unpack_from(blob)[4]
    samples=list(BUNDLE["EVENT"].iter_unpack(blob[-count*BUNDLE["EVENT"].size:])) if count else []
    gpu=scoped[-1][3]-scoped[0][3]
    need(sum(work[k] for k in BUNDLE["CPU"])>0 and waits_report["samples"]>0,"No scoped replay cost or wait observations")
    scored["diagnostics"]=dict(work_total_exclusive_ns=dict(work),observed_scene_gbuffer_candidates=dict(extents),
                scene_extent_unobserved_intervals=last-first-sum(extents.values()),
                work_sample_records=count,work_sample_route_records=sum(first<=s[0]<=last for s in samples),
                work_sample_saturated=count==4096,sampled_gpu_completion_ns=gpu,
                gpu_completion_observed=gpu>0,publication_joins=waits_report)
    return scored


def stress(scene, points):
    left,right = (1,8) if scene=="kokiri" else (24,32)
    values = [b[0]-a[0] for a,b in zip(points,points[1:]) if left*1000000 < b[1] <= right*1000000]
    need(values and min(values)>0, "No complete world-time stress window")
    return {**CAD["score_values"](values),**distribution(values)}


def read_csv(path):
    opener = path.open if path.exists() else lambda **kw: gzip.open(str(path)+".gz","rt",**kw)
    with opener(newline="", encoding="utf-8-sig") as source:
        return list(csv.DictReader(source))


def fork_score(scene, folder):
    rows = read_csv(folder / "app.csv")
    app = [r for r in rows if int(r["world_us"]) >= 0]
    need(len(app) > 2, "No gameplay application events")
    need(all(int(b["frame"]) == int(a["frame"])+1 and int(b["world_us"]) >= int(a["world_us"])
             for a,b in zip(app,app[1:])), "Dropped frames or nonmonotonic gameplay clock")
    need(int(app[-1]["world_us"]) >= (END[scene]+1)*1000000, "Run ended early")
    first = next(i for i,r in enumerate(app) if int(r["ly"]) == 32767)
    last = next(i for i,r in enumerate(app[first+1:],first+1) if int(r["ly"]) == 0)
    need(all(int(r["ly"]) == 32767 for r in app[first:last]), "Unexpected stick during movement")
    need(0 <= int(app[first]["world_us"]) - 5000000 <= 200000 and
         0 <= int(app[last]["world_us"]) - END[scene]*1000000 <= 200000, "Movement missed the protected window")
    points = [(int(r["frame"]),int(r["return_ns"])) for r in app[first:last+1]]
    lower, upper = points[0][0], points[-1][0]
    def score(values):
        return CAD["score_stream"](values,values[0][1],values[-1][1])[0]
    def xyz(row):
        v = [float(row[k]) for k in ("x","y","z")]
        need(all(map(math.isfinite,v)), "Invalid character coordinates")
        return v
    phases = {int(r["frame"]):r for r in read_csv(folder/"phases.csv")}
    need(all(int(phases[f]["return_ns"])==ts for f,ts in points), "Independent native return trace disagrees")
    spans = [(int(phases[f]["renderer_begin_ns"]),int(phases[f]["renderer_end_ns"]),f) for f,_ in points]
    need(all(a<=b for a,b,f in spans) and all(a[1]<b[0] for a,b in zip(spans,spans[1:])),
         "Renderer API spans do not form disjoint app-owned windows")
    starts=[a for a,b,f in spans]
    def owner(entry):
        i=bisect_right(starts,entry)-1
        return spans[i][2] if i>=0 and entry<=spans[i][1] else None
    events=[]
    sizes={}
    unmapped=[]
    for row in read_csv(folder/"host.csv"):
        entry=int(row["rx_entry_ns"])
        frame=owner(entry)
        if frame is None and spans[0][0]<=entry<=spans[-1][1]:
            unmapped.append(entry)
        if frame is not None:
            events.append((frame,int(row["return_ns"]),int(row["result"]),int(row["guest_frame"]),int(row["held"])))
            if int(row["result"]) in (0,1000001003):
                size=f"{row['swap_w']}x{row['swap_h']}"
                sizes[size]=sizes.get(size,0)+1
    need(all(a[1]<b[1] for a,b in zip(events,events[1:])), "Host timestamps out of order")
    need(not unmapped,"In-route Vulkan event has no unique owner")
    shown=[e for e in events if e[2] in (0,1000001003)]
    delivered=[(e[0],e[1]) for e in shown]
    need(len(delivered)>=2,"Fewer than two successful linked host calls")
    expected = 1 if scene == "field" else 0
    need(all(int(r["buttons"])==expected for r in app[first:last]), "Unexpected buttons during movement")
    if scene == "kokiri":
        align = [r for r in app[:first] if int(r["buttons"])==256]
        need(align and 1000000 <= int(align[0]["world_us"]) < 1200000, "Kokiri ZL alignment missing")
    all_native=read_csv(folder/"renderer.csv")
    native = [r for r in all_native if owner(int(r["rx_entry_ns"])) is not None]
    native_note = dict(total=len(all_native),matched=len(native),columns=list(all_native[0]) if all_native else [])
    if native:
        native_note["whole"] = CAD["score_values"]([round(float(r["ms"])*1000000) for r in native if owner(int(r["rx_entry_ns"]))!=lower])
        status_times=[(owner(int(r["rx_entry_ns"])),int(r["status_ns"])) for r in native]
        native_note["status_clock_cadence"]=score(status_times)
        native_note["interval_ms_by_column"]={k:sum(float(row[k]) for row in native if owner(int(row["rx_entry_ns"]))!=lower)
                                            for k in native[0] if k.endswith("_ms")}
        native_note["held"] = sum(int(r["held"]) for r in native)
        native_note["unmatched_app_ids"]=sorted(set(range(lower,upper+1))-{owner(int(r["rx_entry_ns"])) for r in native})
    else:
        raise ValueError("No engine-native frame rows match the movement scope")
    phase_totals={}
    for left,right in (("present_begin_ns","renderer_begin_ns"),("renderer_begin_ns","renderer_end_ns"),
                       ("renderer_end_ns","vcore_back_ns")):
        samples = [int(phases[f][right])-int(phases[f][left]) for f,ts in points[1:]
                   if int(phases[f][left]) and int(phases[f][right])]
        phase_totals[f"{left}_to_{right}"] = dict(samples=len(samples),sum_ns=sum(samples))
    return dict(application=score(points), successful_host_call=score(delivered),
                route_qpc_bounds_ns=[points[0][1],points[-1][1]],
                fps_distributions={name:distribution([b[1]-a[1] for a,b in zip(values,values[1:])])
                                   for name,values in (("application",points),("successful_host_call",delivered))},
                first_present=lower,last_present=upper,route_wall_ns=points[-1][1]-points[0][1],
                host_scope="Renderer API entry within the native application's recorded begin/end timestamps",
                missed_app_ids=sorted(set(range(lower,upper+1))-{e[0] for e in shown}),
                failed_host_ids=[e[0] for e in events if e[2] not in (0,1000001003)],
                held_successes=sum(e[4] for e in shown),
                repeated_picture_ids=len(shown)-len({e[3] for e in shown}),
                successful_swapchain_sizes=sizes,
                phase_totals=phase_totals,renderer_native=native_note,
                stress_application=stress(scene,[(int(r["return_ns"]),int(r["world_us"])) for r in app]),
                start_camera=[float(app[first][k]) for k in ("yaw","pitch")],
                end_camera=[float(app[last][k]) for k in ("yaw","pitch")],
                successful_calls=len(delivered), spawn_xyz=xyz(app[0]),movement_start_xyz=xyz(app[first]),
                terminal_xyz=xyz(app[last]), start_world_us=int(app[first]["world_us"]),end_world_us=int(app[last]["world_us"]))


def offline():
    result = {}
    for scene in END:
        receipt = validate_inputs(scene)
        root = fixture(scene)
        with gzip.open(root/"game.log.gz","rt",errors="replace") as f:
            scored = nx_score(scene, f.read(), root/"cadence.bin.gz")
        with gzip.open(root/"clean-cadence-summary.json.gz") as f:
            history=json.load(f)
            published = history["cadence"]
        for key in ("application","successful_host_call","first_present","last_present","missed_app_ids","failed_host_ids","route_wall_ns"):
            need(scored[key] == published[key], f"{scene}: published {key} differs")
        for key,value in scored["diagnostics"].items():
            if key!="gpu_completion_observed":
                need(value==history["receipt"][key],f"{scene}: historical {key} differs")
        result[scene] = dict(route_sha256=receipt["route_sha256"], save_sha256=receipt["input_save_sha256"],
                             application=scored["application"]["whole"], successful_host_call=scored["successful_host_call"]["whole"],
                             missed_app_ids=scored["missed_app_ids"], exact_rolling_window_agreement=True,
                             exact_replay_gpu_and_wait_diagnostics_agreement=True,
                             work_samples=scored["diagnostics"]["work_sample_route_records"],
                             sampled_gpu_ns=scored["diagnostics"]["sampled_gpu_completion_ns"],
                             scoped_wait_counts=scored["diagnostics"]["publication_joins"]["scoped_waits"])
    return result


if __name__ == "__main__":
    print(json.dumps(offline(),indent=2))
