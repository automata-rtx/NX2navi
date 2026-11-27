from pathlib import Path

root = Path("build")
stage = root / "resource-core-hybrid-player-precision-graph"
scorer = root / "resource-core-hybrid-player-clean-stack/score_clean_stack.py"
s = scorer.read_text(encoding="utf-8")
s = s.replace('ROOT = Path(__file__).resolve().parent\nBUILD = ROOT.parent',
              'ROOT = Path(__file__).resolve().parents[1]\nBUILD = ROOT.parent')
s = s.replace('P = struct.Struct("<I")', '''P = struct.Struct("<I")
PRECISION = tuple(json.loads((ROOT / "offline/schema.json").read_text(encoding="utf-8")))
EVENT = struct.Struct("<5Q")
APP[b"NX2CAD4\\0"] = struct.Struct(f"<QQq{24+len(PRECISION)}Q")''')
s = s.replace("    pass_frames = defaultdict(set)", '    pass_frames = defaultdict(set)\n    observer_windows = []')
s = s.replace('            elif "gfx: window " in line and " swapchain " in line:',
              '''            elif "named-worker reach:" in line or "resource-core reupload proof frame=" in line:
                observer_windows.append(line.strip())
            elif "gfx: window " in line and " swapchain " in line:''')
s = s.replace('    info["observed_matching_color_depth_passes"] = {',
              '''    info["observer_windows"] = observer_windows
    info["observed_matching_color_depth_passes"] = {''')
s = s.replace('header, app_count, host_count, truncated, _ = CAD["HEADER"].unpack_from(blob)',
              'header, app_count, host_count, truncated, event_count = CAD["HEADER"].unpack_from(blob)')
s = s.replace('    need(len(blob) == mid + CAD["DELIVERY"].size * host_count, "invalid capture length")\n'
              '    return list(app_format.iter_unpack(blob[CAD["HEADER"].size:mid])), list(CAD["DELIVERY"].iter_unpack(blob[mid:])), blob',
              '''    end = mid + CAD["DELIVERY"].size * host_count
    need(event_count <= 4096 and (not event_count or header == b"NX2CAD4\\0"), "invalid event count")
    need(len(blob) == end + EVENT.size * event_count, "invalid capture length")
    return list(app_format.iter_unpack(blob[CAD["HEADER"].size:mid])), list(CAD["DELIVERY"].iter_unpack(blob[mid:end])), blob''')
s = s.replace('    for row in apps[1:]:\n        totals.update(dict(zip(WORK[:-2] + EXTRA,row[12:-2])))',
              '''    for row in apps[1:]:
        totals.update(dict(zip(WORK[:-2] + EXTRA + PRECISION,row[12:-2])))''')
s = s.replace('    info.update(work_total_exclusive_ns',
              '''    cadence_v4 = blob[:8] == b"NX2CAD4\\0"
    if cadence_v4:
        event_count = CAD["HEADER"].unpack_from(blob)[4]
        event_tail = blob[len(blob)-event_count*EVENT.size:]
        events = list(EVENT.iter_unpack(event_tail))
        info["work_sample_records"] = len(events)
        info["work_sample_route_records"] = sum(first <= row[0] <= last for row in events)
        info["work_sample_saturated"] = len(events) == 4096
        info["recorded_present_source_formats"] = sorted({r[-1] for r in hosts if first <= r[0] <= last and r[2]})
        info["sampled_gpu_completion_ns"] = apps[-1][3] - apps[0][3]
        columns = ("frame", "guest_us") + EXTRA + PRECISION
        with (run/"precision-intervals.tsv.gz").open("wb") as target:
            with gzip.GzipFile(filename="", fileobj=target, mode="wb", mtime=0) as stream:
                stream.write(("\\t".join(columns) + "\\n").encode())
                for row in apps[1:]:
                    stream.write(("\\t".join(map(str, (row[0],row[2],*row[20:-2]))) + "\\n").encode())
    info.update(work_total_exclusive_ns''')
s = s.replace('    lines.extend(["", f"Wall outside',
              '''    if cadence_v4:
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
    lines.extend(["", f"Wall outside''')
s = s.replace('"work_total_exclusive_ns"', '"work_total_exclusive_ns"')
compile(s, str(scorer), "exec")
(stage / "offline/score_precision.py").write_text(s, encoding="utf-8")

runner = root / "resource-core-hybrid-combined-on-cadence/gameplay/run_field_foreground.py"
s = runner.read_text(encoding="utf-8")
line = '        if basics_full_field:\n            settings["DBG_TEST"] += ";1200:text p;1800:text p;2100:text p"'
if "precision-graph" not in s:
    if s.count(line) != 1:
        raise ValueError("protected runner anchor shifted")
    s = s.replace(line, line + '''
        if basics_candidate and basics_candidate.name == "resource-core-hybrid-player-precision-graph":
            settings.update(ROUTE_CADENCE_GPU="1", ROUTE_CADENCE_WORK="1",
                            NAMED_WORKER_COVERAGE="1", REUPLOAD_PROOF="1")''')
compile(s, str(runner), "exec")
runner.write_text(s, encoding="utf-8")
