"""Compare the native-choice candidate to the clean WIP16 diagnostics on both routes."""
import gzip
import json
from pathlib import Path
import re
import runpy
import sys
import threading

HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
sys.path.insert(0, str(MATCH))
from match_run import run
from visual_check import watch

score = runpy.run_path(str(MATCH / "draw-reuse/score_run.py"))
BASE = {"field": "diagnostic-replay-prebuild-draw-283c3bce1f-05",
        "kokiri": "diagnostic-replay-prebuild-draw-profile-283c3bce1f-01"}


def check(scene, digest, *, suite=HERE, parent_label=None, label_prefix="choice", selection=None):
    parent = score["summarize"](MATCH / "runs" / (parent_label or BASE[scene]) / ("nx-" + scene))
    for attempt in range(1, 7):
        label = f"diagnostic-replay-prebuild-{label_prefix}-{digest[:10]}-{attempt:02}"
        folder = MATCH / "runs" / label / ("nx-" + scene)
        if not folder.exists():
            run(scene, "nx", label, field_prebuild=True, finish_prebuild=True,
                owner_profile=scene == "kokiri", **(selection or {"native_choice": True}))
        row = score["summarize"](folder)
        if row["status"] != "measured" or row["exe"] != digest:
            raise ValueError(f"Unusable diagnostic {folder}: {row.get('reason')}")
        if row["stutter"]["state"] == "observed_compile_linked_hitch":
            (folder / "excluded.txt").write_text("Excluded from performance comparison due to compilation stutter.\n")
            continue
        pair = score["compare"](parent, row, suite / "build.json")
        with gzip.open(folder / "game.log.gz", "rt", errors="replace") as log:
            snapshots = []
            for line in log:
                if "serial_without_repair=" not in line:
                    continue
                values = dict((k, int(v)) for k, v in re.findall(r"(\w+)=(\d+)", line))
                if row["frames"][0] <= values["frame"] <= row["frames"][1]:
                    snapshots.append(values)
        if len(snapshots) >= 2:
            first, last = snapshots[0], snapshots[-1]
            pair["observed_refreshes"] = {k: last[k] - first[k] for k in ("serial_refreshed", "serial_without_repair")}
            pair["observed_refreshes"]["frame_bounds"] = [first["frame"], last["frame"]]
        (folder / f"{label_prefix}-comparison.json").write_text(json.dumps(pair, indent=2))
        print(scene, pair["status"], pair.get("failures"), row["delivered"], row["stutter"], flush=True)
        return
    raise ValueError(f"Repeated compilation hitches on {scene}; inspect capture and cache")


if __name__ == "__main__":
    digest = json.loads((HERE / "build.json").read_bytes())["sha256"]
    threading.Thread(target=watch, daemon=True).start()
    for scene in ("field", "kokiri"):
        check(scene, digest)
