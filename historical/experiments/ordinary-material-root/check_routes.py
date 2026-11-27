"""Record and score one protected WIP30 ordinary-material shadow per save."""
import argparse
import json
import math
from pathlib import Path
import sys
from threading import Event, Thread


HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
sys.path[:0] = [str(HERE), str(MATCH), str(MATCH / "ordered-successor"), str(MATCH / "player-cadence")]

from bench_formal import ARCHIVES, SHOTS, hashes, watch_attempt, write_new
from match_run import RUNS, run, verify_runtime
from match_score import need
from score_player import inspect
from score_receipt import score


PARENT_ARCHIVE = "diagnostic-replay-prebuild-cpu-sample-90360100fd-probe-01"


def compare(parent, candidate):
    stable = ("scene", "route", "save", "uid", "settings_sha256", "cache", "controls")
    equal = {key: parent[key] == candidate[key] for key in stable}
    equal["graphics"] = set(parent["extents"]) == set(candidate["extents"]) and all(
        bool(parent["graphics"][key]) == bool(candidate["graphics"][key]) if key == "before_bloom" else
        parent["graphics"][key] == candidate["graphics"][key] for key in parent["graphics"])
    equal["spawn"] = math.dist(parent["spawn"], candidate["spawn"]) <= .2
    a, b = parent["path"], candidate["path"]
    envelope = a["largest_checkpoint_spacing_m"] + b["largest_checkpoint_spacing_m"] + .1 * math.sqrt(3)
    separation = max(math.dist(x, y) for x, y in zip(a["waypoints"], b["waypoints"], strict=True))
    length_delta = b["path_length_m"] - a["path_length_m"]
    equal["path"] = separation <= envelope and abs(length_delta) <= 2 * envelope
    return dict(matched=all(equal.values()), failures=[key for key, matched in equal.items() if not matched],
                max_separation_m=separation, sampling_envelope_m=envelope, length_delta_m=length_delta,
                visual_states=[parent["visual"]["state"], candidate["visual"]["state"]])


def check(scene, record):
    build = json.loads((HERE / "build.json").read_bytes())
    exe = verify_runtime("nx", ordinary_material_root=True)
    label = f"diagnostic-replay-prebuild-ordinary-material-{build['sha256'][:10]}-probe-01"
    folder = RUNS / label / f"nx-{scene}"
    if record and not folder.exists():
        stop = Event()
        watcher = Thread(target=watch_attempt, args=(folder, exe, stop), daemon=True)
        watcher.start()
        try:
            run(scene, "nx", label, field_prebuild=True, finish_prebuild=True, player_cadence="rich",
                ordinary_material_root=True)
        finally:
            stop.set()
            watcher.join()
    result = inspect(folder)
    need(result["status"] == "measured" and result["exe"] == build["sha256"], str(result))
    parent_folder = RUNS / PARENT_ARCHIVE / f"nx-{scene}"
    parent = inspect(parent_folder)
    need(parent["status"] == "measured" and parent["exe"] == build["parent"], str(parent))
    need(all((folder / name).is_file() for name in SHOTS), "Missing visual capture")
    receipt = json.loads((folder / "run.json").read_bytes())
    before = json.loads((parent_folder / "run.json").read_bytes())["control_environment"]
    controls = receipt["control_environment"].copy()
    need(controls.pop("NX2NAVI_TEXTURE_TABLE_ORDINARY_RECEIPT") == "ab", "Wrong diagnostic mode")
    for key in ("NX2NAVI_INPUT_SCRIPT", "NX2NAVI_ROUTE_CADENCE", "NX2NAVI_ROUTE_CADENCE_WAITS"):
        need(bool(before.pop(key, None)) and bool(controls.pop(key, None)), "Missing route artifact " + key)
    need(controls == before, "Unexpected WIP29/WIP30 diagnostic environment difference")
    output = dict(state="visual_review_pending", movement=compare(parent, result), route=result,
                  ordinary_material=score(folder, receipt["metrics"]), files=hashes(folder, ARCHIVES + SHOTS))
    path = folder / "ordinary-material-receipt.json"
    if not path.exists():
        write_new(path, output)
    else:
        need(json.loads(path.read_bytes()) == output, "Diagnostic receipt was replaced")
    print(path, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--record", action="store_true")
    parser.add_argument("--scene", choices=("kokiri", "field"), required=True)
    args = parser.parse_args()
    check(args.scene, args.record)
