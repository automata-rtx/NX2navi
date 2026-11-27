"""Validate one protected A/B pair and summarize its compact timing rows."""

import gzip
import json
from pathlib import Path
import re
import sys

FIELDS = (
    "full", "default_checks", "final_checks", "unchanged_native", "changed_native",
    "owner_changes", "table_writes", "driver_writes", "whole_rewrites", "resolve_ns", "install_ns",
)
TIMINGS = ("frame_median_ms", "frame_p95_ms", "replay_median_ms", "replay_p95_ms")


def values(line):
    return {key: float(value) if "." in value else int(value)
            for key, value in re.findall(r"(\w+)=([\d.]+)", line)}


def read(root, mode):
    run = json.loads((root / "run.json").read_bytes())
    basics = json.loads((root / "basics.json").read_bytes())
    assert basics["passed"] and run["exit_code"] == 0 and run["world_loaded"], root
    settings = run["settings"].copy()
    assert Path(settings.pop("FLIGHT_DIR")).resolve() == (root / "swapchain-captures").resolve()
    assert settings.pop("TEXTURE_TABLE_DELTA") == str(mode) and settings["TEXTURE_TABLE_DELTA_TRACE"] == "1"
    assert Path(settings.pop("RENDERER_FALLBACK_LOG")).resolve() == (root / "renderer-fallbacks.log").resolve()
    with (root / "renderer-fallbacks.log").open() as fallback:
        assert fallback.readline().startswith("Renderer fallback report"), root
    timings, counters = [], []
    with gzip.open(root / "game.log.gz", "rt", encoding="utf-8", errors="replace") as source:
        for line in source:
            if "resource-core table-delta movement " in line:
                timings.append(values(line))
            elif "resource-core texture-table delta " in line:
                counters.append(values(line))
    assert len(timings) == 1 and timings[0]["frames"] and timings[0]["omitted"] == 0, (root, timings)
    assert counters and all(row["enabled"] == mode for row in counters), (root, counters)
    movement = timings[0]
    # These counters are cumulative at a 60-present cadence. Keep their frame stamp and do
    # not subtract samples at mismatched edges to invent movement-only descriptor counts.
    checkpoint = min(counters, key=lambda row: abs(movement["end"] - row["frame"]))
    identity = {key: run[key] for key in ("scene", "executable_sha256", "route_sha256",
                                         "input_save_sha256", "app_local_route_sha256", "stage_sha256")}
    return {
        "identity": identity,
        "settings": settings,
        "movement": movement,
        "full_refresh_cumulative": {key: checkpoint[key] for key in ("frame", *FIELDS)},
        "horizontal_movement_m": basics["movement"]["horizontal_movement"],
    }


baseline, optimized = [read(Path(path), mode) for mode, path in enumerate(sys.argv[1:])]
assert baseline["identity"] == optimized["identity"], "Executable, route, save, or stage changed"
assert baseline["settings"] == optimized["settings"], "Unmatched game settings"
delta = {key: round(100 * (optimized["movement"][key] / baseline["movement"][key] - 1), 2)
         for key in TIMINGS if baseline["movement"][key]}
for row in (baseline, optimized):
    del row["identity"], row["settings"]
print(json.dumps({"control": baseline, "delta_enabled": optimized, "timing_change_percent": delta}, indent=2))
