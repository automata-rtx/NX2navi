"""Extract comparable stock-visual, fully in-route trace windows."""
from pathlib import Path
from collections import defaultdict
import gzip
import json
import re
from statistics import median


STAGE = Path(__file__).resolve().parents[1]
BUILD = STAGE.parent
LANES = {
    "native allocator": "compatibility-9e33-current-allocator/diagnostic-runs",
    "hybrid 01": "resource-core-hybrid-01/gameplay/diagnostic-runs",
    "9e89": "resource-core-hybrid-player-replay-costs/gameplay/basics",
}
DRAWS = {
    "interval_ms": r"perf: frame (\d+): interval avg ([\d.]+) ms",
    "replay_ms": r"perf: frame (\d+):.*replay avg ([\d.]+) ms",
    "gpu_ms": r"perf: frame (\d+): gpu avg ([\d.]+) ms",
    "gpu_parts_per_60": r"perf: frame (\d+): gpu avg [\d.]+ ms \((\d+) parts timed",
    "gpu_wait_next_submit_ms": r"perf: frame (\d+): gpu idle per frame.*?: ([\d.]+) ms waiting for the next submission",
    "texture_reuploads_per_60": r"perf: frame (\d+): interval avg .*?textures uploaded \d+ re-uploaded (\d+)",
    "effects_commands_per_60": r"resource effects: frame (\d+) commands (\d+)",
    "pool_group_hits_per_60": r"pool preparation: frame (\d+): group hits (\d+)",
    "pool_chunk_hits_per_60": r"pool preparation: frame (\d+): group hits \d+, chunk hits (\d+)",
    "grouped_pool_refills_per_60": r"resource pool group validation: frame (\d+).*?refill_attempts (\d+)",
    "ordered_descriptors_per_60": r"resource prep: frame (\d+):.*? ordered (\d+)",
    "image_declarations_per_60": r"resource command effects: frame (\d+) image_declarations (\d+)",
    "mapped_declarations_per_60": r"resource command effects: frame (\d+).*?mapped declarations (\d+)",
}
WINDOW = re.compile(r"segment: 'movement-start' frames (\d+)-(\d+),.*?: (\d+) frames in ([\d.]+) s, mean ([\d.]+) ms")
EXTENT = re.compile(r"vk_exec: frame (\d+): .* \(full-screen\): .* pass (\d+x\d+), c0 fmt 122 \2.*; d0 fmt 126 \2\b")


def get(folder, scene):
    candidate, = list((BUILD / folder).glob(f"{scene}-*/run.json"))
    receipt = json.loads(candidate.read_bytes())
    gunzip = candidate.with_name("game.log.gz")
    with (gzip.open(gunzip, "rt", encoding="utf-8", errors="replace") if gunzip.exists()
          else candidate.with_name("game.log").open(encoding="utf-8", errors="replace")) as stream:
        lines = list(stream)
    movement, = [m for line in lines if (m := WINDOW.search(line))]
    first, last, count = (int(movement[n]) for n in range(1, 4))
    windows = defaultdict(list)
    extents = set()
    for line in lines:
        if m := EXTENT.search(line):
            if first <= int(m[1]) <= last:
                extents.add(m[2])
        for key, pattern in DRAWS.items():
            if m := re.search(pattern, line):
                if first + 60 <= int(m[1]) <= last:
                    windows[key].append(float(m[2]))
    return dict(exe=receipt["executable_sha256"], route=receipt["route_sha256"], save=receipt["input_save_sha256"],
                settings={k: receipt["settings"].get(k) for k in (
                    "AA", "RENDER_SCALE", "GAME_RES", "WINDOW_SIZE", "REPLAY_ASYNC", "REPLAY_WORKERS",
                    "FPS_LIMIT", "TRACE", "SHOTS", "VK_VALIDATION")},
                report=str(candidate.relative_to(BUILD)), count=count, seconds=float(movement[4]), mean_ms=float(movement[5]),
                matching_logged_extents=sorted(extents),
                work={key: dict(median=median(vals), minimum=min(vals), maximum=max(vals), windows=len(vals))
                      for key, vals in windows.items()})


output = {}
for scene in ("kokiri", "field"):
    rows = {label: get(folder, scene) for label, folder in LANES.items()}
    for info in rows.values():
        if info["save"] != rows["9e89"]["save"] or info["route"] != rows["9e89"]["route"]:
            raise ValueError("Input fixture drift")
    output[scene] = rows
(STAGE / "offline/native_reference.json").write_text(json.dumps(output, indent=2)+"\n", encoding="utf-8")
for scene, rows in output.items():
    for label, vals in rows.items():
        print(scene, label, vals["mean_ms"], vals["matching_logged_extents"],
              {key: round(val["median"], 2) for key,val in vals["work"].items()})
