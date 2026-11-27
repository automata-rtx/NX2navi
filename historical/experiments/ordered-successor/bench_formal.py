"""Prepare and audit the formal Kokiri and Field renderer benchmark."""

import argparse
from dataclasses import dataclass
from datetime import datetime
import json
import math
from pathlib import Path
import re
from statistics import median
import sys
from threading import Event, Thread
import time

HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
sys.path.insert(0, str(MATCH))

from aggregate_match import METRICS, STREAMS, audit, read_log
from compact_warmups import RUNS, verify_path
from match_run import NX, run, verify_runtime
from match_score import END, need, sha, validate_inputs


SCENES = ("kokiri", "field")
INDEX = (1, 2, 3)
MAX_SCORES = 8
RETRYABLE = {"excluded_compile_stutter", "unresolved_compile_attribution"}
PROFILE = "82cf6ed4cec6f96e5a9ab7cd58d36cf20572edebd82db7bc76226a143625e5ab"
WIP26 = "fcb11ef81ea4d1d11b94cd13324676bed00cae3175da3da30aea5460cdcf59cf"
REPLAY = "bc62272a1578e2855a2ef0c02970ae906df026fe366bb995951a82c8aad5466b"
F295 = "f295e2c65873af352b7e33d803021ac15d95fb5fde9bc0573658f29de8697ea7"
FORK = "e28a0d528a86d5cde2dbfadfed3f641215980fc0b3d73f25c4f045a5ed7f713f"
RENDERER = "cc08ed031b927aed011a512c2ef5596cf2da7047a4da19ad0e4a1f5d34a477f8"
PREBUILD = {"NX2NAVI_PIPE_PREBUILD": "1", "NX2NAVI_PREWARM_FULL": "1"}
ARCHIVES = ("run.json", "game.log.gz", "cadence.bin.gz", "waits.bin.gz", "cadence.bin.skips.gz")
SHOTS = ("visual-entry.png", "visual-movement.png")


@dataclass(frozen=True)
class Candidate:
    tag: str
    name: str
    digest: str

    @property
    def exe(self):
        return NX / f"ocarina-{self.name}.exe"

    def selector(self):
        return {"ordered_successor": True} if self.tag == "wip26" else {"lookup_build": True}


SUCCESSOR = Candidate("wip26", "ordered-successor", WIP26)


def candidate_for(tag):
    if tag == "wip26":
        return SUCCESSOR
    path = MATCH / "resource-lookup/build.json"
    need(path.is_file(), f"WIP27 has not been staged. Waiting on the pinned WIP26 child manifest at {path}")
    build = read(path)
    candidate = Candidate("wip27", "resource-lookup", build["sha256"])
    need(build["parent"] == WIP26 and build["version"] == "Beta 1 - WIP 27" and
         build["parent_receipt_sha256"] == sha(HERE / "build.json") and
         re.fullmatch(r"[a-f0-9]{64}", candidate.digest) and build["parent_link_reproduced"] is True and
         Path(build["staged_path"]) == candidate.exe and build["staged_hard_link"] is True,
         "resource-lookup manifest is not the staged WIP26 child")
    return candidate


def read(path):
    verify_path(path)
    return json.loads(path.read_bytes())


def write_new(path, data):
    with path.open("x", encoding="utf-8") as target:
        json.dump(data, target, indent=2)
        target.write("\n")


def hashes(folder, names):
    for path in (RUNS, folder.parent, folder):
        verify_path(path, True)
    result = {}
    for name in names:
        path = folder / name
        verify_path(path)
        result[name] = sha(path)
    return result


def route_folder(kind, scene, index, candidate=SUCCESSOR):
    return RUNS / f"{kind}-{candidate.tag}-{candidate.digest[:10]}-{index:02d}" / f"nx-{scene}"


def controls(receipt):
    env = dict(receipt["control_environment"])
    for key in ("INPUT_SCRIPT", "ROUTE_CADENCE", "ROUTE_CADENCE_WAITS"):
        env["NX2NAVI_" + key] = bool(env["NX2NAVI_" + key])
    return env


def baselines():
    pins = read(HERE / "formal-reference-pins.json")
    qualification = read(MATCH / "comparison/qualification.json")["attempts"]
    qualified = {(row["attempt"], row["engine"], row["scene"]) for row in qualification
                 if row["status"] == "qualified"}
    result = {}
    for scene in SCENES:
        rows = {}
        for lane, engine, binary, labels in (
            ("full_replay", "nx", REPLAY, [f"scored-replay-{REPLAY[:10]}-{i:02d}"
                for i in ((2, 3, 4) if scene == "kokiri" else (2, 3, 5))]),
            ("original_nx", "nx", F295, [f"scored-before-bloom-{i:02d}" for i in INDEX]),
            ("triforce", "fork", FORK, [f"scored-before-bloom-{i:02d}" for i in INDEX]),
        ):
            rows[lane] = []
            for label in labels:
                folder = RUNS / label / f"{engine}-{scene}"
                sealed = pins[f"{label}/{engine}-{scene}"]
                need(hashes(folder, sealed) == sealed, f"Reference archive changed: {folder}")
                receipt = read(folder / "run.json")
                need(receipt["exe_sha256"] == binary and receipt["scene"] == scene and receipt["engine"] == engine,
                     f"Wrong reference identity: {folder}")
                if engine == "nx":
                    need(receipt["settings_sha256"] == PROFILE, f"Mismatched reference profile: {folder}")
                else:
                    need(receipt["renderer_sha256"] == RENDERER, f"Wrong fork renderer: {folder}")
                row = audit(folder)
                need(row["status"] in ("qualified", "measured_pending_review") and row["streams"] and
                     row["details"]["compilation_stutter"]["state"] == "no_observed_compile_linked_hitch" and
                     row["details"].get("entry_visual_review", {}).get("passed") is True and
                     all(row["details"]["graphics"].values()), f"Reference no longer qualifies: {folder}")
                if lane != "full_replay":
                    need((label, engine, scene) in qualified, f"Reference lost its historical qualification: {folder}")
                if engine == "nx":
                    row["driver"] = nvidia_driver(read_log(folder))
                    row["scene_extents"] = sorted(receipt["metrics"]["diagnostics"]["observed_scene_gbuffer_candidates"])
                rows[lane].append((receipt, row, sealed))
        for _, row, _ in rows["full_replay"]:
            need(any(route_match(row["details"]["path_shape"], old["details"]["path_shape"])["passed"]
                     for _, old, _ in rows["triforce"]),
                 f"Full replay lost its matched historical route: {scene} {row['attempt']}")
        result[scene] = rows
    return result


def nvidia_driver(log):
    versions = set(re.findall(r'driver NVIDIA "([^"]+)"', log))
    need(len(versions) == 1, "Missing or ambiguous NVIDIA driver version")
    return versions.pop()


def validate_run(folder, scene, reference, scored, warmups=(), candidate=SUCCESSOR):
    receipt = read(folder / "run.json")
    env = controls(receipt)
    fixture = validate_inputs(scene)
    need(receipt["formal_attempt"] == folder.parent.name and receipt["engine"] == "nx" and
         receipt["scene"] == scene and receipt["exe_sha256"] == candidate.digest and receipt["settings_sha256"] == PROFILE and
         Path(receipt["exe"]) == candidate.exe and
         receipt["source_uid_sha256"] == fixture["account_uid_sha256"], f"Wrong formal identity: {folder}")
    need(not (folder / "excluded.txt").exists() and receipt["verified_foreground"] and
         receipt["overlapping_processes"] == [], f"Excluded, unfocused or overlapping attempt: {folder}")
    for old_receipt, _, _ in reference["full_replay"] + reference["original_nx"]:
        need(env == (controls(old_receipt) | PREBUILD), f"Formal control changed: {folder}")
    for key, filename in (("ROUTE_CADENCE", "cadence.bin"), ("ROUTE_CADENCE_WAITS", "waits.bin")):
        need(Path(receipt["control_environment"]["NX2NAVI_" + key]) == folder / filename,
             f"Wrong recorder output: {folder}")
    log = read_log(folder)
    driver = nvidia_driver(log)
    metrics = receipt["metrics"]
    extents = sorted(metrics["diagnostics"]["observed_scene_gbuffer_candidates"])
    need(metrics["native_present_source_sizes"] == [[3440, 1440]] and extents and
         all((driver, extents) == (old["driver"], old["scene_extents"])
             for _, old, _ in reference["full_replay"] + reference["original_nx"]),
         f"Driver or movement-scope rendering extent differs: {folder}")
    cfg = next((line for line in log.splitlines() if "cfg: nx2navi.ini sets:" in line), "")
    need(all(option in cfg for option in ("framegen = off", "fsr4_fg = 0", "dlss_before_bloom = 1", "replay_async = 0")),
         f"Effective player flags differ: {folder}")
    marks = re.findall(r"input: script frame \d+ at (\d+\.\d+) ms: movement-(start|end)", log)
    need(len(marks) == 2 and [name for _, name in marks] == ["start", "end"] and
         all(0 <= float(clock) - target <= 250 for (clock, _), target in zip(marks, (5000, END[scene] * 1000))),
         f"Scene missed the protected world-time window: {folder}")
    matches = re.findall(r"prewarm: (\d+) records in [^\r\n]+?: (\d+) pipelines built, "
                         r"(\d+) left to build in the background, (\d+) failed, (\d+) already built, (\d+) dropped", log)
    need(len(matches) == 1, f"Graphics prebuild completion log missing or ambiguous: {folder}")
    build = dict(zip(("records", "built", "remaining", "failed", "already_built", "dropped"),
                     map(int, matches[0]), strict=True))
    need(all(build[key] == value for key, value in receipt["startup_prebuild"].items()) and
         build["built"] + build["already_built"] > 0 and build["remaining"] == build["failed"] == 0 and
         build["built"] + build["already_built"] + build["dropped"] == build["records"],
         f"Graphics prebuild did not account for the cache records: {folder}")
    row = audit(folder, formal_binary=candidate.digest, formal_warmups=warmups)
    need(row["status"] in {"measured_pending_review", "qualified"} | RETRYABLE and
         "path_shape" in row["details"] and all(row["details"]["graphics"].values()) and
         receipt["position_review"]["spawn_difference_m"] <= .2,
         f"Formal route audit failed: {folder}: {row['status']} {row['errors']}")
    if scored:
        cache = re.findall(r"library reuse: terminal ([\w-]+) \(recorded hits \d+/\d+, prepared hits (\d+)/\d+", log)
        need(len(cache) == 1 and cache[0][0] in ("sample-reused", "repaired", "repair-complete", "partial", "partial-residency") and
             int(cache[0][1]) > 0, f"Scored cache gate failed: {folder}")
    row["graphics_prebuild"] = build
    row["movement_input_world_ms"] = [float(clock) for clock, _ in marks]
    row["driver"] = driver
    row["scene_extents"] = extents
    return row


def check_seal(folder, scene, scored, excluded=False):
    seal = read(folder / "formal-receipt.json")
    shots = tuple(name for name in SHOTS if not excluded or (folder / name).exists())
    expected = {"attempt": folder.parent.name, "scene": scene, "phase": "scored" if scored else "warm",
                "files": hashes(folder, ARCHIVES + (shots if scored else ()))}
    need(seal == expected, f"Formal archive was replaced: {folder}")
    return seal


def warmups_before(scene, reference, before=None, candidate=SUCCESSOR):
    labels = []
    for index in INDEX:
        folder = route_folder("warm", scene, index, candidate)
        check_seal(folder, scene, False)
        validate_run(folder, scene, reference, False, candidate=candidate)
        if before is not None:
            need((folder / "formal-receipt.json").stat().st_mtime <= before,
                 f"Warm-up was sealed after the scored launch: {folder}")
        labels.append(folder.parent.name)
    return labels


def watch_attempt(folder, exe, stop):
    from visual_check import capture

    offset = 0
    world = movement = None
    while not stop.wait(.8):
        try:
            with (folder / "game.log").open("rb") as log:
                log.seek(offset)
                data = log.read()
                complete = data.rfind(b"\n") + 1
                offset += complete
                data = data[:complete]
            now = time.monotonic()
            if world is None and b"world clock starts at present " in data:
                world = now
            if movement is None and (b"route cadence marker: movement-start " in data or
                                     b"segment: 'movement-start' starts at frame " in data):
                movement = now
            phase = None
            if world is not None and movement is None and 1 <= now - world < 3.5:
                phase = "entry"
            elif movement is not None and 2 <= now - movement < 7:
                phase = "movement"
            if phase:
                path = folder / f"visual-{phase}.png"
                if not path.exists():
                    capture(exe, path)
        except OSError:
            continue


def run_attempt(kind, scene, index, reference, exe, candidate=SUCCESSOR):
    scored = kind == "scored"
    folder = route_folder(kind, scene, index, candidate)
    need(not folder.exists(), f"Attempt already exists and cannot be replaced: {folder}")
    if scored:
        warmups_before(scene, reference, candidate=candidate)
    stop = Event()
    watcher = Thread(target=watch_attempt, args=(folder, exe, stop), daemon=True) if scored else None
    if watcher:
        watcher.start()
    try:
        run(scene, "nx", folder.parent.name, **candidate.selector(), **{f"formal_{candidate.tag}": True},
            field_prebuild=True, finish_prebuild=True)
    finally:
        stop.set()
        if watcher:
            watcher.join()
    receipt = read(folder / "run.json")
    before = datetime.fromisoformat(receipt["desktop"]["visible_at"]).timestamp()
    warmups = warmups_before(scene, reference, before, candidate) if scored else ()
    row = validate_run(folder, scene, reference, scored, warmups, candidate)
    retry = scored and row["status"] in RETRYABLE
    if scored and not retry:
        match_reference_paths(row, reference)
    shots = tuple(name for name in SHOTS if not retry or (folder / name).exists())
    write_new(folder / "formal-receipt.json", dict(attempt=folder.parent.name, scene=scene, phase=kind,
              files=hashes(folder, ARCHIVES + (shots if scored else ()))))
    if retry:
        exclusion = dict(seal_sha256=sha(folder / "formal-receipt.json"), status=row["status"],
                         evidence=row["details"]["compilation_stutter"], errors=row["errors"])
        write_new(folder / "formal-exclusion.json", exclusion)
    status = row["status"] if retry else "review_pending" if scored else "completed"
    print(scene, folder.parent.name, status, flush=True)
    return status


def route_match(a, b):
    envelope = a["largest_checkpoint_spacing_m"] + b["largest_checkpoint_spacing_m"] + .1 * math.sqrt(3)
    distance = max(math.dist(p, q) for p, q in zip(a["waypoints"], b["waypoints"], strict=True))
    delta = a["path_length_m"] - b["path_length_m"]
    return dict(passed=distance <= envelope and abs(delta) <= 2 * envelope,
                max_separation_m=distance, sampling_envelope_m=envelope, length_delta_m=delta)


def match_reference_paths(row, reference):
    checks = {old["attempt"] + "/" + old["engine"]:
              route_match(row["details"]["path_shape"], old["details"]["path_shape"])
              for runs in reference.values() for _, old, _ in runs}
    for lane, runs in reference.items():
        need(any(checks[old["attempt"] + "/" + old["engine"]]["passed"] for _, old, _ in runs),
             f"Route differs from every {lane} reference: {row['attempt']}")
    return checks


def exclusion_record(folder):
    exclusion = read(folder / "formal-exclusion.json")
    need(exclusion["seal_sha256"] == sha(folder / "formal-receipt.json") and
         exclusion["status"] in RETRYABLE and
         (exclusion["evidence"]["observed_count"] > 0 if exclusion["status"] == "excluded_compile_stutter"
          else exclusion["evidence"]["state"].startswith("unresolved_")),
         f"Invalid compile exclusion: {folder}")
    return exclusion


def score_states(scene, candidate=SUCCESSOR):
    states = {}
    for index in range(1, MAX_SCORES + 1):
        folder = route_folder("scored", scene, index, candidate)
        if not folder.exists():
            continue
        excluded = (folder / "formal-exclusion.json").exists()
        check_seal(folder, scene, True, excluded)
        review_path = folder / "formal-review.json"
        if excluded:
            need(not review_path.exists(), f"Compile-excluded attempt cannot carry a visual verdict: {folder}")
            states[index] = exclusion_record(folder)["status"]
        elif review_path.exists():
            review = read(review_path)
            need(review["seal_sha256"] == sha(folder / "formal-receipt.json") and
                 isinstance(review["passed"], bool) and review["entry"].strip() and review["movement"].strip(),
                 f"Invalid or replaced visual verdict: {folder}")
            states[index] = "qualified" if review["passed"] else "visual_rejected"
        else:
            states[index] = "review_pending"
    return states


def fill_scores(states, launch):
    scenes = tuple(states)
    while True:
        progressed = False
        for scene in scenes:
            attempts = states[scene]
            if sum(state in ("qualified", "review_pending") for state in attempts.values()) >= len(INDEX):
                continue
            index = max(attempts, default=0) + 1
            if index <= MAX_SCORES:
                attempts[index] = launch(scene, index)
                progressed = True
        if not progressed:
            return states
        scenes = scenes[::-1]


def compare(references, candidate=SUCCESSOR):
    result = {}
    for scene, reference in references.items():
        scored = []
        per_run = []
        rejected = []
        states = score_states(scene, candidate)
        for index, status in states.items():
            folder = route_folder("scored", scene, index, candidate)
            if status in RETRYABLE or status == "visual_rejected":
                evidence = exclusion_record(folder) if status in RETRYABLE else read(folder / "formal-review.json")
                rejected.append(dict(attempt=folder.parent.name, status=status, disposition=evidence))
                continue
            if len(scored) == len(INDEX):
                continue
            need(status == "qualified", f"Earlier capture needs an entry and movement review: {folder}")
            receipt = read(folder / "run.json")
            seal = check_seal(folder, scene, True)
            review = read(folder / "formal-review.json")
            need(review["seal_sha256"] == sha(folder / "formal-receipt.json") and review["passed"] is True and
                 review["entry"].strip() and review["movement"].strip(), f"Formal visual review missing or failed: {folder}")
            before = datetime.fromisoformat(receipt["desktop"]["visible_at"]).timestamp()
            row = validate_run(folder, scene, reference, True, warmups_before(scene, reference, before, candidate), candidate)
            need(row["status"] not in RETRYABLE and row["details"]["compilation_stutter"]["state"] ==
                 "no_observed_compile_linked_hitch", f"Reviewed capture failed the compilation gate: {folder}")
            checks = match_reference_paths(row, reference)
            scored.append(row)
            per_run.append(dict(attempt=row["attempt"], seal=seal, review=review, startup=row["graphics_prebuild"],
                                cache=row["details"]["cache_state"], stutter=row["details"]["compilation_stutter"],
                                movement_input_world_ms=row["movement_input_world_ms"],
                                scored_frames=[receipt["metrics"][key] for key in ("first_present", "last_present")],
                                movement_wall_seconds=receipt["metrics"]["route_wall_ns"] / 1e9,
                                graphics=row["details"]["graphics"], driver=row["driver"], scene_extents=row["scene_extents"],
                                route_checks=checks, streams=row["streams"]))
        need(len(scored) == len(INDEX), f"{scene} needs three qualifying captures. Run score to fill unused slots.")
        sets = [[row["streams"] for row in scored]] + [[row["streams"] for _, row, _ in v] for v in reference.values()]
        stats = {name: {
            stream: {metric: median(next(item[metric] for item in capture if item["stream"] == stream)
                                    for capture in group) for metric in METRICS}
            for stream in STREAMS}
            for name, group in zip((candidate.tag, *reference), sets, strict=True)}
        result[scene] = {candidate.tag: per_run, f"{candidate.tag}_delta_pct": {lane: {stream: {
            metric: 100 * (value / stats[lane][stream][metric] - 1) for metric, value in vec.items()}
            for stream, vec in stats[candidate.tag].items()} for lane in reference}} | dict(
            exclusions=rejected, reference={lane: [dict(attempt=row["attempt"], receipt_sha256=pins["run.json"],
            cache=row["details"]["cache_state"], streams=row["streams"]) for _, row, pins in runs]
            for lane, runs in reference.items()}, median_fps=stats)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", choices=("preflight", "warm", "score", "review", "status", "compare"))
    parser.add_argument("--candidate", choices=("wip26", "wip27"), default="wip26")
    parser.add_argument("--scene", choices=SCENES)
    parser.add_argument("--index", type=int, choices=range(1, MAX_SCORES + 1))
    parser.add_argument("--entry")
    parser.add_argument("--movement")
    parser.add_argument("--reject", action="store_true")
    args = parser.parse_args()
    candidate = candidate_for(args.candidate)
    need(sha(MATCH / "settings/nx2navi.ini") == PROFILE and
         sha(NX / "nx2navi.ini") == PROFILE, "Current matched profile differs")
    scenes = (args.scene,) if args.scene else SCENES
    if args.stage == "status":
        print(json.dumps({scene: score_states(scene, candidate) for scene in scenes}, indent=2))
        return
    if args.stage == "review":
        need(args.scene and args.index and args.entry and args.entry.strip() and args.movement and args.movement.strip(),
             "Review requires scene, index, entry observations and movement observations")
        folder = route_folder("scored", args.scene, args.index, candidate)
        need(not (folder / "formal-exclusion.json").exists(), "Compile-excluded attempt cannot receive a visual verdict")
        check_seal(folder, args.scene, True)
        write_new(folder / "formal-review.json", dict(seal_sha256=sha(folder / "formal-receipt.json"),
                  passed=not args.reject, entry=args.entry.strip(), movement=args.movement.strip()))
        return
    references = baselines()
    if args.stage == "compare":
        print(json.dumps(dict(exe=candidate.digest, settings=PROFILE, startup_control_difference=PREBUILD,
              caveats=["The scored candidate takes one displayed-client screenshot during movement. The references reviewed entry only.",
                       "The startup check proves positive pipeline-cache use and no observed compile-linked movement hitch. Cache residency can remain partial.",
                       "The shared private caches contain prior benchmark activity. Cache seed identity with the historical launches is unverified.",
                       "Presentation metrics count successful host calls and application returns. Display scan-out is outside both recorders."],
              routes=compare(references, candidate)), indent=2))
        return
    exe = verify_runtime("nx", **candidate.selector())
    need(exe == candidate.exe and sha(exe) == candidate.digest, "Staged executable differs from the formal pin")
    if args.stage == "preflight":
        print(json.dumps({scene: {lane: [row["attempt"] for _, row, _ in runs] for lane, runs in ref.items()}
                          for scene, ref in references.items()}, indent=2))
        return
    if args.stage == "score" and args.index is None:
        states = fill_scores({scene: score_states(scene, candidate) for scene in scenes},
                             lambda scene, index: run_attempt("scored", scene, index, references[scene], exe, candidate))
        print(json.dumps(states, indent=2), flush=True)
        exhausted = [scene for scene, attempts in states.items()
                     if sum(state in ("qualified", "review_pending") for state in attempts.values()) < len(INDEX)]
        need(not exhausted, f"Scoring exhausted {MAX_SCORES} fresh slots for {', '.join(exhausted)}. "
             "Inspect the retained formal-exclusion.json and compressed captures for persistent rejection causes.")
        return
    need(args.stage != "warm" or args.index is None or args.index in INDEX, "Formal warm-up index must be 1 through 3")
    for index in (args.index,) if args.index else INDEX:
        for scene in scenes[::(-1 if index % 2 == 0 else 1)]:
            run_attempt("warm" if args.stage == "warm" else "scored", scene, index, references[scene], exe, candidate)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as error:
        raise SystemExit(str(error)) from None
