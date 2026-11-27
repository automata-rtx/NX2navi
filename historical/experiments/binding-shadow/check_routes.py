"""Run one protected WIP28 movement diagnostic at a time."""
import argparse
import json
from pathlib import Path
import re
import sys
from threading import Event, Thread


HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
sys.path[:0] = [str(MATCH), str(MATCH / "ordered-successor"), str(MATCH / "player-cadence")]

from aggregate_match import read_log
from bench_formal import ARCHIVES, SHOTS, hashes, watch_attempt, write_new
from match_run import RUNS, run, verify_runtime
from match_score import need
from score import score
from score_player import inspect


MODES = ("probe", "groups-off", "groups-on")
RETRYABLE = ("observed_compile_linked_hitch", "unresolved_compile_attribution",
             "unresolved_compile_stutter_attribution")


def group_costs(folder, metrics):
    log = read_log(folder)
    values = {}
    for m in re.finditer(r"address groups frame=(\d+) accepted=(\d+) avoided_rows=(\d+) missed=(\d+) "
                         r"paid_ns=(\d+) joins=(\d+) detaches=(\d+)", log):
        frame, *row = map(int, m.groups())
        if metrics["first_present"] < frame <= metrics["last_present"]:
            need(frame not in values, f"Duplicate group receipt at frame {frame}")
            values[frame] = row
    need(len(values) >= 2, "Missing interior address group receipts")
    low, high = min(values), max(values)
    delta = [b - a for a, b in zip(values[low], values[high], strict=True)]
    need(min(delta) >= 0, "Address group counters went backwards")
    return dict(frames=[low, high], **dict(zip(
        ("accepted", "avoided_rows", "missed", "paid_ns", "joins", "detaches"), delta, strict=True)))


def check(scene, mode):
    build = json.loads((HERE / "build.json").read_bytes())
    exe = verify_runtime("nx", binding_shadow=True)
    for index in range(1, 7):
        label = f"diagnostic-replay-prebuild-bind-shadow-{build['sha256'][:10]}-{mode}-{index:02d}"
        folder = RUNS / label / f"nx-{scene}"
        if (folder / "excluded.txt").is_file():
            continue
        if not folder.exists():
            stop = Event()
            watcher = Thread(target=watch_attempt, args=(folder, exe, stop), daemon=True)
            watcher.start()
            try:
                run(scene, "nx", label, field_prebuild=True, finish_prebuild=True, player_cadence="rich",
                    binding_shadow=mode)
            finally:
                stop.set()
                watcher.join()
        result = inspect(folder)
        if result["status"] in RETRYABLE or result["status"].startswith("unresolved_"):
            with (folder / "excluded.txt").open("x", encoding="utf-8") as f:
                f.write(result["status"] + "\n")
            continue
        need(result["status"] == "measured" and result["exe"] == build["sha256"], str(result))
        need(all((folder / name).is_file() for name in SHOTS), "Missing visual capture")
        receipt = json.loads((folder / "run.json").read_bytes())
        env = receipt["control_environment"]
        need(env["NX2NAVI_BINDING_SHADOW"] == ("1" if mode == "probe" else "0") and
             env["NX2NAVI_TEXTURE_TABLE_ADDRESS_GROUPS"] == ("1" if mode == "groups-on" else "0"),
             "Diagnostic knobs differ from the requested isolated mode")
        output = dict(mode=mode, state="visual_review_pending", route=result,
                      group=group_costs(folder, receipt["metrics"]),
                      files=hashes(folder, ARCHIVES + SHOTS))
        if mode == "probe":
            output["binding"] = score(folder)
        elif mode == "groups-off":
            need(output["group"]["accepted"] == output["group"]["avoided_rows"] == 0,
                 "Address grouping ran with its knob off")
        path = folder / "binding-shadow-receipt.json"
        if not path.exists():
            write_new(path, output)
        else:
            need(json.loads(path.read_bytes()) == output, "Diagnostic receipt was replaced")
        print(path, flush=True)
        return
    raise ValueError("Repeated compile-linked or unresolved stutter")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--record", action="store_true", required=True)
    parser.add_argument("--scene", choices=("kokiri", "field"), required=True)
    parser.add_argument("--mode", choices=MODES, required=True)
    args = parser.parse_args()
    check(args.scene, args.mode)
