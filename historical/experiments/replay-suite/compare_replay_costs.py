"""Re-read archived traces. This tool never launches a game or edits a capture."""
import json
import math
import sys
from collections import Counter
from pathlib import Path
from statistics import mean, median

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from match_score import BUNDLE

RUNS = HERE.parent / "runs"
EXE = HERE / "ocarina-replay-candidate.exe"
FIELDS = BUNDLE["WORK"][:-2] + BUNDLE["EXTRA"] + BUNDLE["PRECISION"]


def p99(xs):
    values = sorted(xs)
    position = (len(values) - 1) * 0.99
    a = math.floor(position)
    return values[a] + (position - a) * (values[math.ceil(position)] - values[a])


def native(folder):
    meta = json.loads((folder / "run.json").read_bytes())
    assert meta["exe_sha256"] == "2430819e2e0f078df7c34d2e0df0890ba1ed7ec09f26b3ad60687b04f3b0a114"
    m = meta["metrics"]
    first, last = m["first_present"], m["last_present"]
    app, host, _ = BUNDLE["read_capture"](folder / "cadence.bin.gz")
    frames = {r[0]: r for r in app}
    shown = [(r[0], r[1]) for r in host if first <= r[0] <= last and r[2]]
    pairs = list(zip(shown, shown[1:]))
    elapsed = [(right - left) / 1e6 for (_, left), (_, right) in pairs]
    delivered = m["fps_distributions"]["successful_host_call"]
    assert abs(p99(elapsed) - 1000 / delivered["p1_low_fps"]) < 0.0001
    assert abs(mean(elapsed) - 1000 / delivered["average_fps"]) < 0.0001
    result = {"application_frames": last-first, "delivered_intervals": len(elapsed),
              "mean_ms": round(mean(elapsed), 2), "p99_ms": round(p99(elapsed), 2)}
    tests = {"draw preparation": ["draw_prepare_excluding_named_ns"],
             "named texture planning": ["named_plan_ns"], "declarations": ["declare_ns"],
             "all four recorded stages": list(BUNDLE["CPU"])}
    for label, keys in tests.items():
        cols = [12 + FIELDS.index(key) for key in keys]
        # Deliberately optimistic stress test. Joined application-frame work may overlap or lag
        # presentation. Removing it one-for-one is a scenario, not a causal attribution.
        costs = [sum(frames[f][c] for f in range(a+1, b+1) for c in cols) / 1e6
                 for (a, _), (b, _) in pairs]
        scenarios = {}
        for share in (.5, 1.0):
            remaining = [max(0, interval - share * cost) for interval, cost in zip(elapsed, costs)]
            scenarios[str(share)] = [round(mean(remaining), 2), round(p99(remaining), 2)]
        result[label] = dict(ms_per_app_frame=round(sum(m["diagnostics"]["work_total_exclusive_ns"][k]
                                                       for k in keys) / (last-first) / 1e6, 2),
                             modeled_mean_p99=scenarios)
    w = m["diagnostics"]["work_total_exclusive_ns"]
    result["route_counts"] = {k:w[k] for k in ("dirty_address", "dirty_fallback", "dirty_frontier_rows",
        "dirty_watch_rows", "all_prepared_cells", "material_lookups", "descriptor_log_writes", "declare_calls")}
    node_sources = ("dirty_cpu_map","dirty_gpu_map","dirty_protection","dirty_bytes","dirty_address",
                    "dirty_content","dirty_schedule","dirty_fallback","dirty_scene")
    result["queued_dependency_nodes_by_cause"] = {k:w[k] for k in node_sources}
    result["address_event_pct_of_queued_nodes"] = round(100*w["dirty_address"]/sum(w[k] for k in node_sources),2)
    return result


def profile(scene):
    path = RUNS / "replay-warm-2430819e2e-02" / ("nx-"+scene) / "replay.profile.gz"
    points, label, _ = BUNDLE["point_rows"](path, EXE)
    stages = Counter()
    paths = Counter()
    residual = Counter()
    for _, _, _, stack in points:
        names = {label(pc) for pc in stack}
        # Mutually exclusive ancestry groups, most specific first. Missing/inlined ancestors
        # remain in their enclosing group. Denominator includes external and wait samples.
        for name in ("named_table_prepare", "named_table_install", "resource_declare", "bind_resources",
                     "prepare_draw_ex", "vk_exec_record"):
            if name in names:
                stages[name] += 1
                break
        else:
            stages["outside or unresolved"] += 1
        if "vk_exec_record" in names and not names.intersection({
                "named_table_prepare","named_table_install","resource_declare","bind_resources","prepare_draw_ex"}):
            for name in ("finish_storage_writes","placed_overlap_written","exec_earlier_prefix","mem_cpu_result_write_hold"):
                if name in names: residual[name] += 1
        for name in ("vk_cpu_sample_prepare_locked", "vk_cpu_sample_feedback_disjoint_locked",
                     "vk_texture_table_sample_locked", "fresh_deps_mark_start_if", "overlaps"):
            if name in names:
                paths[name] += 1
    return dict(samples=len(points), exclusive_stages=stages, overlapping_paths=paths,
                overlapping_paths_outside_four_stages=residual)


def fork(folder):
    m = json.loads((folder / "run.json").read_bytes())["metrics"]
    diag = m["renderer_native"]
    n = diag["whole"]["samples"]
    timers = {k:round(diag["interval_ms_by_column"][k]/n, 2)
              for k in ("replay_ms", "draw_ms", "desc_ms", "tex_lookup_ms", "par_wait_ms")}
    fps=m["fps_distributions"]["successful_host_call"]
    timers.update(delivered_mean_ms=1000/fps["average_fps"], delivered_p99_ms=1000/fps["p1_low_fps"])
    return timers


if __name__ == "__main__":
    report = {}
    for scene in ("field", "kokiri"):
        paths = ([RUNS/"diagnostic-replay-prebuild-2430819e2e-01"/"nx-field"] if scene == "field" else
                 sorted(RUNS.glob("scored-replay-2430819e2e-*/nx-kokiri")))
        ref = [fork(d) for d in sorted(RUNS.glob("scored-before-bloom-*/fork-"+scene))]
        assert len(ref) == 3
        report[scene] = dict(native={d.parent.name:native(d) for d in paths}, owner_samples=profile(scene),
                             fork_medians_over_three_routes={k:round(median(x[k] for x in ref),3) for k in ref[0]})
    print(json.dumps(report, indent=2))
