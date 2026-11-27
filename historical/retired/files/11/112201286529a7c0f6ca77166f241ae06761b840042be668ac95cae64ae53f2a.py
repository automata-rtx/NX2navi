"""Review a complete protected Field route with exact screenshot time anchors."""
import argparse
from collections import Counter
import csv
import gzip
import json
from pathlib import Path
import re
import sys

import numpy as np
from PIL import Image, ImageDraw

OUT = Path(__file__).resolve().parent
sys.path.insert(0, str(OUT))
from route_review import load_run

COUNTS = ("shaders_xlated", "draws_skip_pipe", "draws_skip_shader", "pipe_bg_used", "pipe_built",
          "pipe_waited", "oneshot_waited", "tex_up", "tex_reup", "tex_new", "tex_alias")
TIMES = ("pipe_ms", "xlate_ms", "tex_ms", "astc_ms", "fence_ms", "drain_ms")
RANGES = {"around-22": (20.0, 25.0), "around-50": (47.0, 55.0)}
PRESSURE = re.compile(r"system commit (?:low|no longer low)|"
                      r"\b(?:failed|deferred|refused|stale|discarded|pressure|admission|budget|unavailable)\b",
                      re.I)
RESOURCE = re.compile(r"\b(?:texture|storage|image|resource|memory|allocator|vma|pool|commit)\b", re.I)
FRAME = re.compile(r"\b(?:perf: (?:slow )?frame |frame=)([0-9]+)")


def rows_for(root, evidence):
    selected = {}
    start = evidence["world"]["present"]
    for tsv in sorted((root / "swapchain-captures").glob("*/frames.tsv")):
        with tsv.open("rt", newline="", encoding="utf-8", errors="replace") as stream:
            for row in csv.DictReader((s for s in stream if not s.startswith("#")), delimiter="\t"):
                frame, guest = int(row["frame"]), int(row["guest_presents"])
                if guest < start or (frame in selected and selected[frame]["image"]):
                    continue
                path = tsv.parent / f"f{frame:06d}.png"
                image = path if row["thumb"] == "1" and path.is_file() else None
                selected[frame] = {**{name:int(row[name]) for name in COUNTS},
                                   **{name:float(row[name]) for name in TIMES},
                                   "frame":frame, "guest":guest, "t_ms":float(row["t_ms"]),
                                   "interval_ms":float(row["interval_ms"]), "image":image}
    rows = [row for _, row in sorted(selected.items())]
    # The screenshots mark the first present at or after a known game time. Interpolation
    # distributes capped display intervals between those anchors for neighborhood comparisons.
    guests = np.asarray([row["guest"] for row in rows])
    elapsed = np.cumsum(np.minimum([row["interval_ms"] for row in rows], 1000 / 15))
    anchors = [(start, 0)] + [(entry["guest_present"], second) for second, entry in evidence["captures"].items()]
    end = evidence["segments"][-1]
    anchors.append((end["last_frame"], end["world_end"]))
    axis = np.interp([guest for guest,_ in anchors], guests, elapsed)
    for row, second in zip(rows, np.interp(elapsed, axis, [second for _,second in anchors])):
        row["estimated_world_seconds"] = round(second, 3)
    return rows


def channel_metrics(path, world):
    with Image.open(path) as image:
        rgb=np.asarray(image.convert("RGB"), dtype=np.int16)
    h,w,_=rgb.shape
    minimum=rgb.min(axis=2)
    maximum=rgb.max(axis=2)
    white=(minimum>=185)&(maximum-minimum<=40)
    red=(rgb[:,:,0]>=75)&(rgb[:,:,0]>=rgb[:,:,1]+35)&(rgb[:,:,0]>=rgb[:,:,2]+25)

    def region(mask, box):
        x0,y0,x1,y1=(round(span*part) for span,part in zip((w,h,w,h),box))
        return float(mask[y0:y1,x0:x1].mean())

    if world < 12:
        white_box=(0.025,0.68,0.45,0.98)
    elif world < 18.5:
        white_box=(0.025,0.48,0.45,0.65)
    else:
        white_box=(0.025,0.72,0.44,0.98)
    left_red=(0.055,0.32,0.28,0.457)
    return {
        "bright_vegetation":region(white,white_box),
        "red_left_landmark":region(red,left_red),
        "red_in_scene":max(region(red, box) for box in ((0,.30,.38,.62),(.31,.30,.69,.62),(.62,.30,1,.62))),
    }


def pressure_windows(root, windows):
    with gzip.open(root/"game.log.gz","rt",errors="replace") as stream:
        log=list(stream)
    stamped=[(i,int(found[1])) for i,line in enumerate(log,1) if (found:=FRAME.search(line))]
    messages={name:[] for name in windows}
    for i,line in enumerate(log,1):
        if not (PRESSURE.search(line) and RESOURCE.search(line)):
            continue
        older=next((row for row in reversed(stamped) if row[0]<=i),None)
        newer=next((row for row in stamped if row[0]>=i),None)
        if not older or not newer:
            continue
        for name,bounds in windows.items():
            first,last=bounds
            if older[1]<=last and newer[1]>=first and 0<=newer[1]-older[1]<180:
                messages[name].append({"line":i,"near_host_frames":[older[1],newer[1]],"text":line.strip()})
    readiness=[{"line":i,"text":line.strip()} for i,line in enumerate(log,1)
               if re.search(r"pipeline-cache-play\.bin:|shader-answers\.bin|library reuse: terminal|"
                            r"pipeline.*(?:synchron|thread)|compute pipelines created at their first dispatch|"
                            r"prebuild.*compute|system commit",line,re.I)]
    return messages,readiness


def examine(root, pictures=False):
    run,evidence=load_run(root)
    rows=rows_for(root,evidence)
    images=[row for row in rows if row["image"]]
    for row in images:
        row.update(channel_metrics(row["image"],row["estimated_world_seconds"]))
    windows={}
    for name,(a,b) in RANGES.items():
        window=[row for row in rows if a<=row["estimated_world_seconds"]<=b]
        if not window:
            continue
        tally=Counter()
        for row in window:
            tally.update({count:row[count] for count in COUNTS})
        windows[name]={"near_host_frames":[window[0]["frame"],window[-1]["frame"]],"samples":len(window),
                       "counter_sums":dict(tally),
                       "time_ms_sums":{field:round(sum(row[field] for row in window),3) for field in TIMES}}
    messages,readiness=pressure_windows(root,{key: value["near_host_frames"] for key,value in windows.items()})
    for name,r in windows.items():
        r["bounded_pressure_observations"]=messages[name]
    for second in (22,50):
        capture=evidence["captures"][second]
        rows_at_cut=[row for row in images if row["guest"]==capture["guest_present"]]
        windows[f"world-{second}-exact"]={"guest":capture,"wsi_rows":rows_at_cut}
    peaks=[]
    for key,minimum in (("bright_vegetation",.012),("red_left_landmark",.007),("red_in_scene",.006)):
        group=[]
        def push():
            if group:
                peak=max(group,key=lambda row:row[key])
                peaks.append({"metric":key,"first_frame":group[0]["frame"],"last_frame":group[-1]["frame"],
                              "peak":peak})
        for row in images:
            if row[key]<minimum:
                continue
            if group and row["frame"]-group[-1]["frame"]>3:
                push()
                group=[]
            group.append(row)
        push()
    if pictures:
        samples=[]
        for key in range(2,71,4):
            samples.append((f"Route around {key}s",min(images,key=lambda row:abs(row["estimated_world_seconds"]-key))))
        samples += [(f"{item['metric']} peak", item["peak"]) for item in peaks]
        width,height=265,165
        page=Image.new("RGB",(width*4,height*((len(samples)+3)//4)),"#202126")
        draw=ImageDraw.Draw(page)
        for i,(label,row) in enumerate(samples):
            x,y=i%4*width+5,i//4*height+4
            draw.text((x,y),f"{label}  f{row['frame']}  w~{row['estimated_world_seconds']:.1f}",fill="white")
            with Image.open(row["image"]) as src:
                src.thumbnail((width-9,height-22),Image.Resampling.LANCZOS)
                page.paste(src.convert("RGB"),(x,y+17))
        page.save(OUT/"field-complete-route.png")
    return {"run":str(root),"settings":run["settings"],"windows":windows,
            "available_post_world_wsi":len(images),"post_world_recorder_rows":len(rows),
            "whole_route_counter_sums":{field:sum(row[field] for row in rows) for field in COUNTS},
            "visual_review_candidates":peaks,"cache_and_global_commit_logs":readiness}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    accepted = OUT.parent.with_name("resource-core-hybrid-03") / "gameplay/diagnostic-runs"
    reference = next(accepted.glob("field-*-native-game-aa"))
    all_runs = {"accepted_parent":examine(reference.resolve(strict=True)),
                "candidate":examine(args.candidate.resolve(strict=True), pictures=True)}
    out = OUT / "field-complete-route-and-pressure.json"
    out.write_text(json.dumps(all_runs, indent=2, default=str) + "\n", encoding="utf-8")
    for name, record in all_runs.items():
        print(name, record["available_post_world_wsi"], "available WSI frames,",
              len(record["visual_review_candidates"]), "visual candidates")
    print(out)


if __name__ == "__main__":
    main()
