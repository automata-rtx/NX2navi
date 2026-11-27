"""Preserve two exact route captures and write a compact offline index."""

import csv
import gzip
from hashlib import file_digest
import json
from pathlib import Path
import shutil
import sys


def digest(path, opener=open):
    with opener(path, "rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def compress(path):
    path = path.resolve(strict=True)
    zipped = path.with_suffix(path.suffix + ".gz")
    raw_size = path.stat().st_size
    sha = digest(path)
    with path.open("rb") as source, gzip.open(zipped, "wb", compresslevel=6) as target:
        shutil.copyfileobj(source, target)
    if digest(zipped, gzip.open) != sha:
        raise ValueError(f"round-trip digest disagrees for {path}")
    if zipped.stat().st_size < raw_size:
        path.unlink()
    return {"path": zipped.name, "sha256_uncompressed": sha, "raw_bytes": raw_size,
            "compressed_bytes": zipped.stat().st_size}


def load(path):
    return json.loads(path.read_bytes())


def top(rows, wall, count=5):
    fields = list(rows)[:count]
    return [(x["name"], round(x["ns"] / 1e6, 3), round(100 * x["ns"] / wall, 2)) for x in fields]


def compact(root, run):
    receipt = load(run / "run.json")
    basics = load(run / "basics.json")
    analysis = run / "frame-chain-report"
    report = load(analysis / "summary.json")
    app = report["application_present"]
    host = report["host_delivery"]
    scene = receipt["scene"]
    if not (basics["passed"] and receipt["compressed_log_verified"] and
            receipt["route_sha256"] == receipt["app_local_route_sha256"]):
        raise ValueError(f"route or acceptance receipt failed for {run}")
    with (analysis / "intervals.tsv").open(encoding="utf-8", newline="") as stream:
        counts = {key: 0 for key in ("application", "host")}
        for row in csv.DictReader(stream, delimiter="\t"):
            counts[row["boundary"]] += 1
    if counts != {"application": app["intervals"], "host": host["intervals"] if host else 0}:
        raise ValueError(f"interval record counts disagree for {run}")
    raw = run / "frame-chain.bin"
    with raw.open("rb") as stream:
        assert stream.readline() == b"NX2FC1\n"
        header = dict(x.split("=") for x in stream.readline().decode().split())
    if int(header["overflow"]) or int(header["limit"]) != report["diagnostics"]["recorded_events"]:
        raise ValueError(f"capture is truncated or overflowed for {run}")
    paths = {}
    for name, path in {"timeline": raw, "intervals": analysis / "intervals.tsv",
                       "ranked_details": analysis / "summary.json"}.items():
        item = compress(path)
        item["path"] = (path.parent / item["path"]).relative_to(root).as_posix()
        paths[name] = item
    render = [row for row in app["cpu_threads"] if row["role"] in ("render", "replay")]
    host_summary = {key: host[key] for key in ("first_frame", "last_frame", "intervals", "duration_ns", "mean_fps")} if host else None
    return {
        "scene": scene, "run": run.relative_to(root).as_posix(), "executable_sha256": receipt["executable_sha256"],
        "route_sha256": receipt["route_sha256"], "protected_state_unchanged": basics["protected_state_unchanged"],
        "markers": {key: basics["movement"][key] for key in ("movement_start", "movement_end")},
        "application": {key: app[key] for key in ("first_frame", "last_frame", "intervals", "duration_ns", "mean_fps")},
        "host": host_summary, "wall_activity": top(app["wall_activity"], app["duration_ns"]),
        "render_replay_exclusive": [{"thread": row["thread"], "role": row["role"],
                                    "costs": top(row["exclusive_paths"], app["duration_ns"])} for row in render],
        "gpu_timestamp_union": top(app["gpu_timestamp_union"], app["duration_ns"]),
        "gpu_uncalibrated_spans": report["diagnostics"]["uncalibrated_gpu_span_count"],
        "host_without_successful_delivery": len(report["diagnostics"]["application_frames_without_successful_host_delivery"]),
        "host_failed_attempts": len(report["diagnostics"]["failed_delivery_attempts"]),
        "slowest_application_ms": round(report["slowest_application_intervals"][0]["duration_ns"] / 1e6, 3),
        "events": report["diagnostics"]["recorded_events"], "artifacts": paths,
    }


def main(root, runs):
    results = [compact(root, run) for run in runs]
    if {r["scene"] for r in results} != {"kokiri", "field"} or len({r["executable_sha256"] for r in results}) != 1:
        raise ValueError("expected Kokiri and Field from the same recorder executable")
    lines = ["# Kokiri and Hyrule Field frame chains", "",
             f"Recorder SHA-256 `{results[0]['executable_sha256']}`. Protected foreground saves with synchronous replay and game AA/scale.",
             "", "| Route | Guest movement | App intervals | App elapsed | Host intervals | Events |",
             "|---|---:|---:|---:|---:|---:|"]
    for row in results:
        a, m = row["application"], row["markers"]
        lines.append(f"| {row['scene'].title()} | {m['movement_start']['world_ms']/1000:.3f}–{m['movement_end']['world_ms']/1000:.3f} s "
                     f"| {a['intervals']} | {a['duration_ns']/1e9:.3f} s | {(row['host'] or {}).get('intervals', 0)} | {row['events']:,} |")
    for row in results:
        lines.extend(["", f"## {row['scene'].title()}", "",
                      "App wall, without overlapping categories. " +
                      " · ".join(f"{name} {percent:.1f}%" for name, _, percent in row["wall_activity"][:3]) + "."])
        for thread in row["render_replay_exclusive"][:2]:
            lines.append(f"{thread['role'].title()} exclusive scopes. " +
                         " · ".join(f"`{name}` {ms / 1000:.2f} s" for name, ms, _ in thread["costs"][:3]) + ".")
        links = [f"[{name.replace('_', ' ')}]({item['path']})" for name, item in row["artifacts"].items()]
        links.append(f"[run receipt]({row['run']}/run.json)")
        lines.extend(["", " · ".join(links)])
    lines.extend(["", "CPU scopes measure elapsed wall on each thread; threads and timestamped GPU work overlap. Unobserved time stays unresolved. "
                  "Host completion denotes successful present-call return. No physical display delivery or scan-out is measured.",
                  "", "Use `frame_chain_report.py <timeline.bin.gz> --log <game.log.gz> --out <scratch>` to rerank offline. "
                  "The interval TSV keeps machine-readable durations, wall categories, exclusive CPU paths and GPU categories by interval.",
                  "", "[Machine-readable route index](frame-chain-index.json)"])
    (root / "frame-chain-index.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    (root / "frame-chain-index.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    for row in results:
        print(row["scene"], row["events"], row["application"]["intervals"], sum(v["raw_bytes"] - v["compressed_bytes"] for v in row["artifacts"].values()))


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve(strict=True), [Path(p).resolve(strict=True) for p in sys.argv[2:]])
