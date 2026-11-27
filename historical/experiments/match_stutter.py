"""Join in-route blocking evidence to native application return intervals."""
from bisect import bisect_right
import re
from statistics import median
from match_score import BUNDLE, read_csv
from match_skips import held_hitches, skips


def inspect_stutter(scene,engine,folder,log,metrics):
    first,last=metrics["first_present"],metrics["last_present"]
    observed=[]
    candidates=[]
    unresolved_overlap=[]
    blocked={}
    if engine=="nx":
        capture=folder/"cadence.bin.gz"
        app,host,_=BUNDLE["read_capture"](capture if capture.exists() else folder/"cadence.bin")
        for m in re.finditer(r"worst frame (\d+): ([\d.]+) ms; shader translation ([\d.]+), pipeline build ([\d.]+)",log):
            i,d,x,p=m.groups()
            blocked[int(i)]=(float(d),float(x),float(p))
        for m in re.finditer(r"slow frame (\d+): ([\d.]+) ms; blocked pipeline ([\d.]+) xlate ([\d.]+)",log):
            i,d,p,x=m.groups()
            blocked[int(i)]=(float(d),float(x),float(p))
        native={b[0]:(b[1]-a[1])/1e6 for a,b in zip(app,app[1:]) if first<b[0]<=last}
    else:
        app=[(int(r["frame"]),int(r["return_ns"])) for r in read_csv(folder/"app.csv")]
        native={b[0]:(b[1]-a[1])/1e6 for a,b in zip(app,app[1:]) if first<b[0]<=last}
        phases=[r for r in read_csv(folder/"phases.csv") if first<int(r["frame"])<=last]
        begin=[int(r["renderer_begin_ns"]) for r in phases]
        for r in read_csv(folder/"renderer.csv"):
            stamp=int(r["rx_entry_ns"])
            index=bisect_right(begin,stamp)-1
            if index>=0 and stamp<=int(phases[index]["renderer_end_ns"]):
                blocked[int(phases[index]["frame"])]=r
    m=median(native.values())
    # The established fork frame-rank tool inspects intervals above 1.5 times the route median.
    # NX reports cause attribution at quarter-frame scale. A separate excess-budget test catches
    # an isolated synchronous wait long enough to create a typical relative hitch on its own.
    slow={i:ms for i,ms in native.items() if ms>1.5*m}
    measured=0
    for i,d in slow.items():
        row=blocked.get(i)
        if row is None: continue
        if engine=="nx":
            logged,x,p=row
            if abs(logged-d)>max(0.3,0.01*d): continue
            measured+=1
            if x+p>0:
                entry=dict(app_frame=i,application_ms=d,renderer_blocked_pipeline_ms=p,renderer_blocked_translation_ms=x)
                if x+p>=min(.25*d,.5*m): observed.append(entry)
                else: candidates.append(entry)
        else:
            measured+=1
            wait=float(row["pipe_wait_ms"])
            count=int(row["pipe_waits"])
            translated=float(row["translate_ms"])
            pipelines=float(row["pipelines_ms"])
            if not (wait or translated or pipelines): continue
            duration=float(row["ms"])
            join=float(row["par_wait_ms"])
            longest_lower=wait/count if count else 0.0
            entry=dict(app_frame=i,application_ms=d,renderer_frame=int(row["frame"]),renderer_ms=duration,
                       summed_draw_wait_ms=wait,wait_count=count,longest_single_wait_lower_ms=longest_lower,
                       replay_ms=float(row["replay_ms"]),helper_join_ms=join,translation_ms=translated,
                       pipeline_lookup_build_ms=pipelines)
            # The sum may count overlapping workers. At least one wait lasted sum/count; the
            # overlap lower bound only credits the portion forced inside the helper join. A
            # nearly frame-long individual wait can itself hold the presenting replay job.
            material=min(.25*d,.5*m)
            if longest_lower>=material and duration>=1.5*m and (
                    max(0.0,longest_lower+join-duration)>=material or longest_lower>=.8*duration):
                observed.append(entry)
            else:
                candidates.append(entry)
                if wait>=material and duration>=1.5*m:
                    unresolved_overlap.append(i)
    delivery_hitches=[]
    skip_file=folder/"cadence.bin.skips.gz"
    if engine=="nx" and skip_file.is_file():
        delivery_hitches=held_hitches(host,skips(BUNDLE["read_bytes"](skip_file)),first,last)
    state="observed_compile_linked_hitch" if observed or delivery_hitches else (
           "unresolved_slow_frame_coverage" if measured<len(slow) else
           "unresolved_parallel_wait_overlap" if unresolved_overlap else "no_observed_compile_linked_hitch")
    return dict(state=state,route_median_ms=m,relative_hitch_threshold_ms=1.5*m,
                scoped_intervals=len(native),slow_intervals=len(slow),slow_intervals_with_joined_diagnostics=measured,
                unresolved_frame_ids=sorted(i for i in slow if i not in blocked),
                unresolved_parallel_wait_frame_ids=unresolved_overlap,
                observed_count=len({r["app_frame"] for r in observed+delivery_hitches}),
                strongest_evidence=sorted(observed,key=lambda x:-x["application_ms"])[:12],
                held_delivery_hitches=sorted(delivery_hitches,key=lambda x:-x["successful_present_gap_ms"])[:8],
                other_timed_activity_count=len(candidates),other_timed_examples=sorted(candidates,key=lambda x:-x["application_ms"])[:5],
                policy="Application return above 1.5× route median with material synchronous shader or pipeline blocking. Material blocking reaches one quarter of the interval or half a median interval. Fork per-worker sums use average wait as a lower bound for the longest individual wait and require helper-join overlap or a nearly frame-long individual wait. When explicit frame dispositions are recorded, a successful-present gap above 1.5× its route median containing a frame withheld for pending shaders or pipelines also qualifies.")
