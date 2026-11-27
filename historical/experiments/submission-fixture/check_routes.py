"""Record or score one protected original-submission capture per save."""
import argparse
import json
import math
from pathlib import Path
import runpy
import sys
from threading import Event, Thread


HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
sys.path[:0] = [str(HERE), str(MATCH), str(MATCH / "ordered-successor"), str(MATCH / "player-cadence"),
                str(MATCH / "submission-output")]

from bench_formal import ARCHIVES, SHOTS, hashes, watch_attempt, write_new
from match_run import RUNS, SUBMISSION_FIXTURE_WINDOWS, run, verify_runtime
from match_score import need
from score_inputs import observe, partial
from score_output import read as score_output
from score_player import inspect


PARENT = "scored-wip27-7d0295a4a3-01"
WIP27 = "7d0295a4a3ac897f03dec25c4daccf2f1680990ba65638b725656a6b57b4d324"
COMPILE_HITCH = "observed_compile_linked_hitch"


def movement(before, after):
    equal = {key: before[key] == after[key] for key in
             ("scene", "route", "save", "uid", "settings_sha256", "controls")}
    equal["graphics"] = set(before["extents"]) == set(after["extents"]) and all(
        bool(before["graphics"][key]) == bool(after["graphics"][key]) if key == "before_bloom" else
        before["graphics"][key] == after["graphics"][key] for key in before["graphics"])
    equal["spawn"] = math.dist(before["spawn"], after["spawn"]) <= .2
    a, b = before["path"], after["path"]
    envelope = a["largest_checkpoint_spacing_m"] + b["largest_checkpoint_spacing_m"] + .1 * math.sqrt(3)
    distance = max(math.dist(x, y) for x, y in zip(a["waypoints"], b["waypoints"], strict=True))
    length_delta = b["path_length_m"] - a["path_length_m"]
    equal["path"] = distance <= envelope and abs(length_delta) <= 2 * envelope
    return dict(matched=all(equal.values()), failures=[key for key, same in equal.items() if not same],
                max_separation_m=distance, sampling_envelope_m=envelope, length_delta_m=length_delta,
                cache_states=[before["cache"], after["cache"]],
                visual_states=[before["visual"]["state"], after["visual"]["state"]])


def validated_inputs(log, first, last, setting):
    try:
        specimen = partial(observe(log))
        wanted = [tuple(map(int, pair.split(":"))) for pair in setting.split(",")]
        need(len(specimen) == len(wanted), "Missing configured capture window")
        for window, (start, epochs) in enumerate(wanted):
            row = specimen[window]
            need(row["app_epochs"] == epochs and first < row["apps"][0] <= row["apps"][1] <= last and
                 start <= row["world_us"][0] < start + 1_000_000, "Capture window did not start in the expected movement")
    except (OSError, KeyError, ValueError) as error:
        return dict(state="incomplete_input_window", reason=str(error))
    return dict(state="window_inputs_partial", coverage="selected_windows_only",
                windows={str(window): summary for window, summary in specimen.items()},
                complete_original_commands=all(row["complete_command_submissions"] == row["submissions"]
                                               for row in specimen.values()),
                exact_dynamic_sources=False)


def automated(receipt):
    # Operator review is independently archived and can arrive after the capture receipt.
    result = dict(receipt)
    result["route"] = {k: v for k, v in receipt["route"].items() if k != "visual"}
    result["movement"] = {k: v for k, v in receipt["movement"].items() if k != "visual_states"}
    if pair := receipt.get("wip31_pair"):
        result["wip31_pair"] = dict(pair, movement={k: v for k, v in pair["movement"].items() if k != "visual_states"})
    return result


def check(scene, record, successor=False):
    lane = MATCH / "submission-fixture-next" if successor else HERE
    build = json.loads((lane / "build.json").read_bytes())
    selector = {"submission_fixture_next" if successor else "submission_fixture": True}
    exe = verify_runtime("nx", **selector)
    setting = SUBMISSION_FIXTURE_WINDOWS[scene]
    parent_folder = RUNS / PARENT / f"nx-{scene}"
    parent = inspect(parent_folder)
    need(parent["status"] == "measured" and parent["exe"] == WIP27, str(parent))
    if successor:
        prior_run = f"diagnostic-replay-prebuild-submission-{build['parent'][:10]}-probe-01"
        prior_folder = RUNS / prior_run / f"nx-{scene}"
        if (prior_folder / "excluded.txt").is_file():
            prior_folder = RUNS / (prior_run[:-2] + "02") / f"nx-{scene}"
        prior = inspect(prior_folder)
        need(prior["status"] == "measured" and prior["exe"] == build["parent"], str(prior))
        output_score = runpy.run_path(str(MATCH / "submission-output-next/score_output.py"))["read"]
    else:
        need(parent["exe"] == build["parent"], str(parent))
        output_score = score_output
    label_prefix = "submission-next" if successor else "submission"
    for index in (1, 2):
        label = f"diagnostic-replay-prebuild-{label_prefix}-{build['sha256'][:10]}-probe-{index:02}"
        folder = RUNS / label / f"nx-{scene}"
        excluded = folder / "excluded.txt"
        if excluded.is_file():
            need(excluded.read_text().strip() == COMPILE_HITCH, "Existing capture was excluded for another reason")
            continue
        if record and not folder.exists():
            stop = Event()
            watcher = Thread(target=watch_attempt, args=(folder, exe, stop), daemon=True)
            watcher.start()
            try:
                run(scene, "nx", label, field_prebuild=True, finish_prebuild=True, player_cadence="rich", **selector)
            finally:
                stop.set()
                watcher.join()
        result = inspect(folder)
        if result["status"] == COMPILE_HITCH:
            with excluded.open("x", encoding="utf-8") as note:
                note.write(COMPILE_HITCH + "\n")
            continue
        need(result["status"] == "measured" and result["exe"] == build["sha256"], str(result))
        need(all((folder / name).is_file() for name in SHOTS), "Missing visual capture")
        candidate = json.loads((folder / "run.json").read_bytes())
        before = json.loads((parent_folder / "run.json").read_bytes())["control_environment"]
        controls = candidate["control_environment"].copy()
        need(controls.pop("NX2NAVI_SUBMISSION_FIXTURE", None) == setting, "Wrong selected windows")
        for key in ("NX2NAVI_INPUT_SCRIPT", "NX2NAVI_ROUTE_CADENCE", "NX2NAVI_ROUTE_CADENCE_WAITS"):
            need(bool(before.pop(key, None)) and bool(controls.pop(key, None)), "Missing protected route artifact " + key)
        need(controls == before, "Unexpected WIP27/WIP31 control difference")
        log = folder / "game.log.gz"
        try:
            edges = output_score(log)
        except (OSError, KeyError, ValueError) as error:
            edges = dict(state="incomplete_output_observation", reason=str(error))
        output = dict(state="visual_review_pending", route=result, movement=movement(parent, result),
                      inputs=validated_inputs(log, *result["frames"], setting),
                      outputs=edges,
                      files=hashes(folder, ARCHIVES + SHOTS))
        if successor:
            prior_log = prior_folder / "game.log.gz"
            output["wip31_pair"] = dict(movement=movement(prior, result), exe=prior["exe"],
                capture=str(prior_folder), inputs=validated_inputs(prior_log, *prior["frames"], setting),
                files=hashes(prior_folder, ARCHIVES + SHOTS))
        output = json.loads(json.dumps(output))
        receipt = folder / "submission-fixture-partial.json"
        if not receipt.exists():
            write_new(receipt, output)
        else:
            need(automated(json.loads(receipt.read_bytes())) == automated(output), "Capture receipt was replaced")
        print(receipt, flush=True)
        return
    raise ValueError("The initial capture and one retry both had compile-linked hitches")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--record", action="store_true")
    parser.add_argument("--successor", action="store_true", help="select the WIP32 bounded-capture correction")
    parser.add_argument("--scene", choices=("kokiri", "field"), required=True)
    args = parser.parse_args()
    check(args.scene, args.record, args.successor)
