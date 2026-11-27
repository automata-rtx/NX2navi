"""Rank low-frequency replay stacks against exact application intervals."""

import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
import gzip
from hashlib import file_digest, sha256
import json
from pathlib import Path
import re
import runpy
import struct
import subprocess


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT.parent
CAD = runpy.run_path(str(ROOT / "offline/score_cadence.py"))
APP = {b"NX2CAD2\0": struct.Struct("<QQq19Q"), b"NX2CAD3\0": struct.Struct("<QQq24Q")}
EXTRA = ("all_prepared_cells", "material_lookups", "direct_continuation_plans",
         "continuation_preserved_cells", "descriptor_log_writes")
WORK = ("named_plan_ns", "named_install_ns", "draw_prepare_excluding_named_ns", "declare_ns",
        "named_plan_calls", "named_install_calls", "draw_prepare_calls", "declare_calls",
        "scene_candidate_width", "scene_candidate_height")
CPU = WORK[:4]
NM = Path.home() / "AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/nm.exe"
P = struct.Struct("<I")
PRECISION = tuple(json.loads((ROOT / "offline/schema.json").read_text(encoding="utf-8")))
EVENT = struct.Struct("<5Q")
APP[b"NX2CAD4\0"] = struct.Struct(f"<QQq{24+36}Q")
APP[b"NX2CAD5\0"] = struct.Struct(f"<QQq{24+51}Q")
APP[b"NX2CAD6\0"] = struct.Struct(f"<QQq{24+57}Q")
APP[b"NX2CAD7\0"] = struct.Struct(f"<QQq{24+len(PRECISION)}Q")
WAIT = {"ntdll.dll", "kernelbase.dll", "kernel32.dll", "win32u.dll"}
SCENE_PASS = re.compile(
    r"vk_exec: frame (\d+): .* \(full-screen\): .* pass (\d+x\d+),"
    r" c0 fmt 122 \2.*; d0 fmt 126 \2\b"
)


def read(path):
    return json.loads(path.read_bytes())


def need(result, reason):
    if not result:
        raise ValueError(reason)


def read_bytes(path):
    return gzip.decompress(path.read_bytes()) if path.suffix == ".gz" else path.read_bytes()


def compact(path, data):
    target = path.with_suffix(path.suffix + ".gz")
    if path.suffix == ".gz":
        return path
    target.write_bytes(gzip.compress(data, compresslevel=6, mtime=0))
    need(read_bytes(target) == data, f"failed gzip round-trip {path.name}")
    if target.stat().st_size < len(data):
        path.unlink()
    return target


def parse_receipts(run):
    receipt = read(run / "run.json")
    basic = read(run / "basics.json")
    settings = receipt["settings"]
    need(basic["passed"] and basic["protected_state_unchanged"] and receipt["private_profile_removed"] and
         receipt["route_sha256"] == receipt["app_local_route_sha256"] and receipt["compressed_log_verified"] and
         receipt["exit_code"] == 0 and receipt["full_script"], "protected route failed")
    need(settings["FPS_LIMIT"] == "60" and settings["VK_PRESENT"] == "immediate" and settings["FRAMEGEN"] == "off" and
         settings["REPLAY_ASYNC"] == "0" and settings["AA"] == "game" and settings["RENDER_SCALE"] == "game" and
         settings["PROFILE_RAW"] == "1" and not any(settings.get(k) for k in ("TRACE", "TEXTURE_TABLE_DELTA_TRACE",
                                                                    "FRAME_CHAIN", "REPLAY_ROUTE_ATTRIBUTION")),
         "clean-capture setting drift")
    marks, info = {}, {}
    pass_frames = defaultdict(set)
    observer_windows = []
    with gzip.open(run / "game.log.gz", "rt", encoding="utf-8", errors="replace") as f:
        for line in f:
            if match := re.search(r"route cadence marker: (movement-(?:start|end)) frame=(\d+)", line):
                need(match[1] not in marks, "repeated movement marker")
                marks[match[1]] = int(match[2])
            elif match := re.search(r"route cadence: adjacent clock read minimum positive ns=(\d+)", line):
                info["min_observed_clock_delta_ns"] = int(match[1])
            elif "replay cadence:" in line:
                info.setdefault("renderer_notes", []).append(line.strip())
            elif "library reuse: terminal " in line:
                info["startup_warmth"] = line.split("library reuse: terminal ", 1)[1].strip()
            elif "route cadence: app=" in line:
                need("overflow=0 complete=1" in line, "incomplete recorder flush")
                info["recorder_footer"] = line.strip()
            elif match := SCENE_PASS.search(line):
                pass_frames[match[2]].add(int(match[1]))
            elif "named-worker reach:" in line or "resource-core reupload proof frame=" in line:
                observer_windows.append(line.strip())
            elif "route waits: attempted=" in line:
                info["waits_complete"] = "complete=1" in line
            elif ("resource-core texture-indirect" in line or
                  "resource-core direct named bank admitted" in line):
                observer_windows.append(line.strip())
            elif "gfx: window " in line and " swapchain " in line:
                info["swapchain"] = line.strip()
            elif "frame rate:" in line and "60 fps" in line:
                info.setdefault("pacing", []).append(line.strip())
    need(set(marks) == {"movement-start", "movement-end"} and info.get("recorder_footer"), "marker or recorder evidence missing")
    info.update(scene=receipt["scene"], executable_sha256=receipt["executable_sha256"], route_sha256=receipt["route_sha256"],
                saved_inputs=receipt["input_save_sha256"], settings=settings, movement=basic["movement"])
    start, stop = marks["movement-start"], marks["movement-end"]
    info["observer_windows"] = observer_windows
    info["waits_complete"] = info.get("waits_complete")
    info["observed_matching_color_depth_passes"] = {
        size: dict(frame_count=len(frames), first_frame=min(frames), last_frame=max(frames),
                   movement_frame_count=sum(start <= frame <= stop for frame in frames))
        for size, frames in sorted(pass_frames.items())
    }
    need(0 <= start-basic["movement"]["movement_start"]["present"] <= 1 and
         0 <= stop-basic["movement"]["movement_end"]["present"] <= 1, "points and input marker disagree")
    return start, stop, info


def read_capture(path):
    blob = read_bytes(path)
    header, app_count, host_count, truncated, event_count = CAD["HEADER"].unpack_from(blob)
    need(header in APP and not truncated, "bad or truncated clean capture")
    app_format = APP[header]
    mid = CAD["HEADER"].size + app_format.size * app_count
    end = mid + CAD["DELIVERY"].size * host_count
    need(event_count <= 4096 and (not event_count or header in (b"NX2CAD4\0", b"NX2CAD5\0", b"NX2CAD6\0", b"NX2CAD7\0")), "invalid event count")
    need(len(blob) == end + EVENT.size * event_count, "invalid capture length")
    return list(app_format.iter_unpack(blob[CAD["HEADER"].size:mid])), list(CAD["DELIVERY"].iter_unpack(blob[mid:end])), blob


def nt_exports(path):
    """Locate bounded Windows export stubs for confirmed common wait calls."""
    data = path.read_bytes()
    pe = P.unpack_from(data, 60)[0]
    sections = struct.unpack_from("<H",data,pe+6)[0]
    opt_size = struct.unpack_from("<H",data,pe+20)[0]
    export = P.unpack_from(data,pe+24+112)[0]
    section = pe+24+opt_size
    ranges = [struct.unpack_from("<IIII", data, section+40*i+8) for i in range(sections)]

    def locate(rva):
        return next(raw+rva-va for vs,va,sz,raw in ranges if va <= rva < va+max(vs,sz))

    _, name_count, funcs, names, ords = struct.unpack_from("<IIIII",data,locate(export)+20)
    result = {}
    for i in range(name_count):
        name_pos=locate(P.unpack_from(data,locate(names)+4*i)[0])
        name=data[name_pos:data.index(b"\0",name_pos)].decode("ascii")
        ordinal=struct.unpack_from("<H",data,locate(ords)+2*i)[0]
        rva=P.unpack_from(data,locate(funcs)+4*ordinal)[0]
        if name.startswith(("NtWait", "ZwWait", "NtDelayExecution", "ZwDelayExecution", "NtGdiDdDDIWait")):
            result[rva]=name
    return sorted(result), result


def symbols(exe):
    # nm includes static functions used within replay; the link map alone only has public labels.
    pe = exe.open("rb")
    with pe:
        dos=pe.read(64)
        pe.seek(P.unpack_from(dos,60)[0]+48)
        base=struct.unpack("<Q",pe.read(8))[0]
    with subprocess.Popen([str(NM), "-n", str(exe)], stdout=subprocess.PIPE) as child:
        found={}
        for line in child.stdout:
            if match := re.match(rb"^([0-9a-fA-F]{8,16}) [tT] (\S+)", line):
                loc=int(match[1],16)-base
                if loc>=0 and match[2] not in (b".text",):
                    found.setdefault(loc,match[2].decode("utf-8",errors="replace"))
        need(child.wait()==0 and found, "could not map candidate static symbols")
    return sorted(found),found


def point_rows(path, exe):
    data=read_bytes(path)
    base=None
    modules=[]
    points=[]
    count=None
    for line in data.decode("utf-8",errors="replace").splitlines():
        pieces=line.split()
        if not pieces: continue
        if pieces[0]=="base": base=int(pieces[1],16)
        if pieces[0]=="module":
            start,size,name=line.split(None,3)[1:]
            modules.append((int(start,16),int(size,16),Path(name)))
        if pieces[0]=="raw-samples":
            need(pieces[2]=="overflow" and pieces[3]=="0","sampler overflow")
            count=int(pieces[1])
        if pieces[0]=="point":
            points.append(tuple(map(int,pieces[1:4]))+(tuple(int(x,16) for x in pieces[4:]),))
    exe_mod=next((x for x in modules if x[0]==base),None)
    need(exe_mod and count and len(points)==count,"missing point records or module map")
    addresses,names=symbols(exe)
    exports={}
    for start,_,path in modules:
        if path.name.lower() not in WAIT or not path.is_file(): continue
        try:
            exports[start]=nt_exports(path)
        except (OSError, ValueError, StopIteration, struct.error):
            continue
    cache={}

    def label(pc):
        if pc in cache: return cache[pc]
        if base <= pc < base+exe_mod[1]:
            i=bisect_right(addresses,pc-base)-1
            result=names[addresses[i]] if i>=0 else "unmapped executable"
        else:
            module=next((x for x in modules if x[0]<=pc<x[0]+x[1]),None)
            if module is None: result="unmapped outside"
            else:
                start,_,path=module
                keys,entries=exports.get(start,([],{}))
                i=bisect_right(keys,pc-start)-1
                result=f"{path.name}!{entries[keys[i]]}" if i>=0 and pc-start-keys[i]<32 else f"{path.name}!+{pc-start:x}"
        cache[pc]=result
        return result

    return points,label,data


def summarize(app, points, label):
    ends=[x[1] for x in app]
    lengths={now[0]:now[1]-prior[1] for prior,now in zip(app,app[1:])}
    slow_ids={f for f,_ in sorted(lengths.items(),key=lambda x:-x[1])[:max(1,len(lengths)//10)]}
    windows=defaultdict(list)
    for timestamp,suspend,tid,stack in points:
        i=bisect_right(ends,timestamp)
        if not i or i==len(ends): continue
        frame,_,world,*_=app[i]
        windows["whole"].append((frame,suspend,tid,stack))
        windows[f"guest_{world//5_000_000*5}s"].append((frame,suspend,tid,stack))
        if frame in slow_ids: windows["slowest_tenth"].append((frame,suspend,tid,stack))
    outputs={}
    for name, rows in windows.items():
        leaf, inclusive, families = Counter(), Counter(), defaultdict(lambda:defaultdict(Counter))
        states=Counter()
        for frame, cost, tid, stack in rows:
            chain=[label(pc) for pc in stack]
            if not chain:
                states["missing context"]+=1
                continue
            top=chain[0]
            leaf[top]+=1
            inclusive.update(set(chain))
            if any("named_table_prepare" in s for s in chain): family="named plan"
            elif any("named_table_install" in s for s in chain): family="named install"
            elif any("prepare_draw_ex" in s or "bind_resources" in s for s in chain): family="draw prep outside named"
            elif any("resource_declare" in s for s in chain): family="declaration"
            elif any("vk_exec_record" in s for s in chain): family="other replay"
            else: family="no verified replay ancestry"
            if "!" in top and top.split("!",1)[1].startswith(("NtWait","ZwWait","NtDelay","ZwDelay","NtGdiDdDDIWait")):
                states["observed wait stub"]+=1
            elif "!" in top and top.split("!",1)[0].lower() in WAIT:
                states["OS unresolved"]+=1
            elif "!" not in top and not top.startswith("unmapped"):
                states["executable instruction"]+=1
            else:
                states["external or unresolved instruction"]+=1
            view=families[family]
            view["leaf"][top]+=1
            view["inclusive"].update(set(chain))
            view["paths"][" <- ".join(chain[:12])]+=1
        outputs[name]=dict(attempts=len(rows), unique_frames=len({r[0] for r in rows}),
            blocked_suspend_upper_ns=sum(r[1] for r in rows), maximum_suspend_ns=max((r[1] for r in rows),default=0),
            states=dict(states),leaf=leaf.most_common(20),inclusive=inclusive.most_common(24),
            families={family:{key:c.most_common(12) for key,c in lists.items()} for family,lists in families.items()})
    need(outputs.get("whole",{}).get("attempts"),"no replay samples joined to scored app intervals")
    return outputs


def main():
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("run",type=Path)
    cli.add_argument("--exe", type=Path, default=ROOT/"ocarina.exe")
    args=cli.parse_args()
    run=args.run
    first,last,info=parse_receipts(run)
    capture=run/"cadence.bin"
    points=run/"replay-points.txt"
    if not capture.exists(): capture=capture.with_suffix(".bin.gz")
    if not points.exists(): points=points.with_suffix(".txt.gz")
    apps,hosts,blob=read_capture(capture)
    report,intervals=CAD["score"]([r[:12] for r in apps],hosts,first,last)
    apps=[r for r in apps if first<=r[0]<=last]
    totals=Counter()
    extents=Counter()
    for row in apps[1:]:
        totals.update(dict(zip(WORK[:-2] + EXTRA + PRECISION,row[12:-2])))
        if (size:=row[-2:])!=(0,0): extents[f"{size[0]}x{size[1]}"]+=1
    with args.exe.open("rb") as exe:
        need(file_digest(exe, "sha256").hexdigest() == info["executable_sha256"],
             "executable does not match the run receipt")
    samples,label,raw=point_rows(points,args.exe)
    rankings=summarize(apps,samples,label)
    elapsed=report["route_wall_ns"]
    captures={path.name:{"sha256_uncompressed":sha256(data).hexdigest(),"bytes":len(data),
                         "packed_bytes":compact(path,data).stat().st_size}
              for path,data in ((capture,blob),(points,raw))}
    cadence_v4 = blob[:8] in (b"NX2CAD4\0", b"NX2CAD5\0", b"NX2CAD6\0", b"NX2CAD7\0")
    if cadence_v4:
        event_count = CAD["HEADER"].unpack_from(blob)[4]
        event_tail = blob[len(blob)-event_count*EVENT.size:]
        events = list(EVENT.iter_unpack(event_tail))
        info["work_sample_records"] = len(events)
        info["work_sample_route_records"] = sum(first <= row[0] <= last for row in events)
        info["work_sample_saturated"] = len(events) == 4096
        info["recorded_present_source_formats"] = sorted({r[-1] for r in hosts if first <= r[0] <= last and r[2]})
        info["sampled_gpu_completion_ns"] = apps[-1][3] - apps[0][3]
        columns = ("frame", "guest_us") + EXTRA + PRECISION[:len(apps[0])-27]
        with (run/"precision-intervals.tsv.gz").open("wb") as target:
            with gzip.GzipFile(filename="", fileobj=target, mode="wb", mtime=0) as stream:
                stream.write(("\t".join(columns) + "\n").encode())
                for row in apps[1:]:
                    stream.write(("\t".join(map(str, (row[0],row[2],*row[20:-2]))) + "\n").encode())
    info.update(work_total_exclusive_ns=dict(totals),observed_scene_gbuffer_candidates=dict(extents),
                scene_extent_unobserved_intervals=(last-first)-sum(extents.values()))
    if info["settings"].get("ROUTE_CADENCE_WAITS"):
        need(info.get("waits_complete"), "missing or incomplete wait capture footer")
        waits = run/"waits.bin"
        if not waits.exists(): waits = waits.with_suffix(".bin.gz")
        scored_waits = runpy.run_path(str(ROOT / "offline/score_waits.py"))
        raw_waits = read_bytes(waits)
        info["publication_joins"] = scored_waits["score"](raw_waits, apps, hosts)
        captures[waits.name] = {"sha256_uncompressed": sha256(raw_waits).hexdigest(), "bytes": len(raw_waits),
                                "packed_bytes": compact(waits,raw_waits).stat().st_size}
    result=dict(cadence=report,receipt=info,profile=rankings,inputs=captures)
    (run/"clean-cadence-summary.json.gz").write_bytes(gzip.compress(json.dumps(result,ensure_ascii=True).encode(),mtime=0))
    CAD["write_rows"](run/"cadence-intervals.tsv.gz",intervals)
    whole=rankings["whole"]
    application=report["application"]["whole"]
    lines=[
        f"# Stock {info['scene'].title()} cadence and replay stacks", "",
        f"`{info['executable_sha256']}`. Full app route {elapsed/1e9:.3f}s across {application['samples']} intervals, "
        f"{application['mean_fps']:.3f} FPS mean, {application['p1_low_fps']:.3f} FPS 1% low.",
        f"Successful host presents {report['successful_host_call']['whole']['p1_low_fps']:.3f} FPS 1% low, "
        f"{len(report['missed_app_ids'])} scoped IDs missing a successful host event.", "",
        "| Scoped replay work | Exclusive wall | Call count |", "|---|---:|---:|",
    ]
    for name in CPU:
        call=WORK[CPU.index(name)+4]
        lines.append(f"| {name} | {totals[name]/1e9:.3f} s | {totals[call]:,} |")
    if all(key in totals for key in EXTRA):
        lines.extend(["", "| Texture table work | Count |", "|---|---:|"])
        lines.extend(f"| {name} | {totals[name]:,} |" for name in EXTRA)
    if cadence_v4:
        lines.extend(["",
            f"Physical descriptor writes {totals['physical_writes']:,}. Cut rotations without a driver write "
            f"{totals['cut_without_writes']:,}/{totals['cut_rotations']:,}.",
            f"Dirty rows first marked through watcher/frontier/retry/authored "
            f"{totals['dirty_watch_rows']:,}/{totals['dirty_frontier_rows']:,}/"
            f"{totals['dirty_retry_rows']:,}/{totals['dirty_authored_rows']:,}.",
            "Journal source counts are newly queued dependency nodes in visitation order, not summable unique rows.",
            f"Opt-in GPU timestamp readings {totals['gpu_sampled_parts']:,}, misses {totals['gpu_missed_parts']:,}, "
            f"{info['sampled_gpu_completion_ns']/1e6:.2f} ms measured on the queue. "
            "This is a sampled submission-part total, including mirror prologues where timed. "
            "Completion times can fall in a later app interval.",
            f"CPU-side mirror copies recorded {totals['mirror_to_bytes']:,} bytes to the mirror and "
            f"{totals['mirror_from_bytes']:,} bytes from it. Texture upload source bytes "
            f"{totals['texture_up_source_bytes']:,} across {totals['texture_upload_calls']:,} calls.",
            f"Bounded source and cell samples {info['work_sample_route_records']:,}, "
            f"present source format IDs {info['recorded_present_source_formats']}.",
            "[Per-interval precision counters](precision-intervals.tsv.gz)"])
        if blob[:8] in (b"NX2CAD6\0", b"NX2CAD7\0"):
            lines.extend(["", f"Finite proof accepted {totals['proof_legacy_only_accepted']:,} legacy-only changes; "
                f"hard rejections mapping/protection/bytes/ordered/closed "
                f"{totals['proof_race_mapping']:,}/{totals['proof_race_protection']:,}/"
                f"{totals['proof_race_bytes']:,}/{totals['proof_race_ordered']:,}/{totals['proof_race_closed']:,}."])
    if blob[:8] == b"NX2CAD7\0":
        lines.extend(["", f"Partial capture accepted {totals['capture_range_accepted']:,}; "
            f"rechecked rows {totals['capture_range_rechecked_rows']:,}; "
            f"unavailable {totals['capture_range_unavailable']:,}; "
            f"late recheck failures {totals['capture_range_recheck_failed']:,}."])
    lines.extend(["", f"Wall outside those four scopes: {(elapsed-sum(totals[k] for k in CPU))/1e9:.3f} s. "
                  "Prefix-specific work overlaps them.", "",
                  f"Replay sample attempts {whole['attempts']:,} in {whole['unique_frames']:,} app intervals. "
                  f"Suspend-call through resume upper sum {whole['blocked_suspend_upper_ns']/1e6:.2f} ms, "
                  f"maximum {whole['maximum_suspend_ns']/1e6:.2f} ms. States {whole['states']}.", "",
                  "Samples were randomized in wall time. Executable addresses and unresolved OS or driver frames do not establish "
                  "on-CPU time or blocking by themselves. The raw profiles retain missing contexts and exact app timestamp joins.", "",
                  f"Recorder attachment candidates {dict(extents)}. "
                  f"The recorder did not identify a candidate in {info['scene_extent_unobserved_intervals']} intervals. "
                  f"Stock logs independently show matching color/depth full-screen pass extents "
                  f"{', '.join(info['observed_matching_color_depth_passes']) or 'unobserved'}. "
                  "Pipeline waits expose only selected passes. These cannot establish per-frame scene resolution.", "",
                  "[Machine-readable spans, attribution and receipts](clean-cadence-summary.json.gz) · "
                  "[Per-interval cadence](cadence-intervals.tsv.gz) · [Run receipt](run.json)"])
    (run/"clean-cadence-summary.md").write_text("\n".join(lines)+"\n",encoding="utf-8")
    print("\n".join(lines))


if __name__ == "__main__":
    main()
