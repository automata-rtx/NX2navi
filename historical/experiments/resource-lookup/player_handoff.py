"""Verify WIP27 handoff evidence without staging files, launching or publishing."""

import argparse
import gzip
import hashlib
import json
import math
import os
from pathlib import Path
import re
import runpy
import sys


HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
PROJECT = MATCH.parents[1]
sys.path.insert(0, str(MATCH / "ordered-successor"))

import bench_formal as formal
from match_score import END, SAVES, validate_inputs


def load_publisher():
    return runpy.run_path(str(PROJECT / ".worktrees/resource-path/tools/publish_latest_build.py"))


def check_player_layout(candidate, publisher):
    root = publisher["ROOT"]
    state = formal.read(publisher["STATE"])
    pin = formal.read(publisher["FREEZE"])
    active = Path(state["target"])
    shortcut = Path(state["shortcut"])
    profile = publisher["PROFILE"]
    formal.need(pin == {"exe_sha256": formal.sha(active), "target": str(active), "shortcut": str(shortcut),
                        "shortcut_sha256": formal.sha(shortcut)} and state["exe_sha256"] == pin["exe_sha256"],
                "The frozen desktop shortcut or executable changed")
    formal.need(active == root / "versions" / state["exe_sha256"][:16] / "ocarina.exe" and
                Path(state["working_directory"]) == active.parent and Path(state["profile"]) == profile and
                state["wscript"]["args"] == f'--profile "{profile}"', "Existing player layout changed")
    slots = publisher["SLOTS"]
    account = publisher["account"](profile)
    formal.need(formal.sha(profile / "account.uid") == formal.sha(SAVES / "account.uid") and
                all(formal.sha(account / slot / name) == formal.sha(SAVES / scene / "slot_02" / name)
                    for scene, slot in slots.items() for name in ("progress.sav", "caption.sav")),
                "Existing save payloads differ from the exact protected two-save fixtures")

    # Verify the current player's real assets. The formal INI and private benchmark assets are never selected.
    local = {name.casefold() for name in publisher["inspect_dependencies"](active)}
    imports = {name.casefold() for name in publisher["executable_imports"](candidate.exe)}
    recorded = {name.casefold() for name in formal.read(HERE / "build.json")["imports"]}
    formal.need(imports == recorded, "WIP27 PE imports differ from its build receipt")
    system = Path(os.environ["WINDIR"]) / "System32"
    missing = sorted(name for name in imports if name not in local and not name.startswith(("api-ms-win-", "ext-ms-"))
                     and not (system / name).is_file())
    formal.need(not missing, f"Missing player PE import dependencies: {missing}")
    for name in publisher["SUPPORT"]:
        formal.need((active.parent / name).samefile(root / "support" / name), f"Player support identity changed: {name}")
    manual = publisher["MANUAL"]
    expected = {entry.name: entry for entry in manual.iterdir()
                if entry.name in ("exefs", "romfs", "mods") or entry.name.startswith("romfs-patches-")}
    expected["shader-cache"] = publisher["SHADERS"]
    for name, source in expected.items():
        formal.need((active.parent / name).resolve(strict=True) == source.resolve(strict=True),
                    f"Player asset path changed: {name}")
    ini = active.parent / "nx2navi.ini"
    formal.need(formal.sha(ini) != formal.PROFILE, "Player INI has been replaced by the benchmark profile")
    build = formal.read(HERE / "build.json")
    for filename, field in (("link.rsp", "response_sha256"), ("overlay.json", "overlay_sha256")):
        formal.need(formal.sha(HERE / "objects" / filename) == build[field], f"WIP27 {filename} changed")
    formal.need((HERE / candidate.exe.name).samefile(candidate.exe) and formal.sha(candidate.exe) == candidate.digest,
                "Staging receipt does not match the executable hard link and SHA-256")

    proposed = root / "versions" / candidate.digest[:16]
    if proposed.exists():
        formal.need(proposed.is_dir() and not proposed.is_junction() and
                    (proposed / "ocarina.exe").is_file() and formal.sha(proposed / "ocarina.exe") == candidate.digest and
                    (proposed / "nx2navi.ini").is_file() and formal.sha(proposed / "nx2navi.ini") == formal.sha(ini),
                    "Existing proposed player slot must be reconciled before use")
    return dict(active_binary=state["exe_sha256"], candidate_binary=candidate.digest,
                candidate_binary_receipt_sha256=formal.sha(HERE / "build.json"),
                candidate_player_path=str(proposed / "ocarina.exe"), working_directory=str(proposed),
                shortcut_settings_source=str(ini), settings_sha256=formal.sha(ini),
                profile=str(profile), profile_options_sha256=formal.sha(account / "option.sav"),
                profile_account_sha256=formal.sha(account / "account.sav"), existing_save_slots=slots, imports=sorted(imports),
                local_imports=sorted(imports & local), asset_roots={k: str(v.resolve()) for k, v in expected.items()},
                latest_build_is_frozen=True, compatible_loader_layout=True,
                protected_normal_player_playtest="not supplied")


def reopen_formal(candidate):
    routes = formal.compare(formal.baselines(), candidate)
    evidence = json.dumps(routes, sort_keys=True, separators=(",", ":"), allow_nan=False).encode("utf-8")
    deltas = {scene: {reference: {stream: values["average_fps"] for stream, values in streams.items()}
                      for reference, streams in route["wip27_delta_pct"].items()} for scene, route in routes.items()}
    return hashlib.sha256(evidence).hexdigest(), deltas


def observe_smoke(scene, content):
    spawn = re.search(r"world clock starts at present [^\n]+\(the player at ([-.\d]+) ([-.\d]+) ([-.\d]+)\)", content)
    marks = list(re.finditer(r"input: script frame \d+ at (\d+\.\d+) ms: movement-(start|end)", content))
    clock = [float(mark[1]) for mark in marks]
    moved = 0
    if spawn and len(marks) == 2:
        origin = list(map(float, spawn.groups()))
        points = re.findall(r"debug: tick \d+: p = .*?; player ([-.\d]+) ([-.\d]+) ([-.\d]+)",
                            content[marks[0].end():marks[1].start()])
        moved = max((math.dist(origin, list(map(float, point))) for point in points), default=0)
    passed = (bool(spawn) and [mark[2] for mark in marks] == ["start", "end"] and moved > 0 and
              all(0 <= actual - target <= 250 for actual, target in zip(clock, (5000, END[scene] * 1000))) and
              all(marker not in content for marker in ("FATAL:", "player cadence:", "route waits:", "route cadence:")))
    return dict(world_loaded=bool(spawn), movement_world_ms=clock, movement_m=moved, passed=passed)


def verify_smoke(candidate, plan):
    directory = HERE / f"player-smoke-{candidate.digest[:16]}"
    receipts = {}
    allowed = {"NX2NAVI_INPUT_SCRIPT", "NX2NAVI_INPUT", "NX2NAVI_ASSUME_FOCUS", "NX2NAVI_PIPELINE_CACHE",
               "NX2NAVI_SHADER_CACHE", "NX2NAVI_DBG_TEST"}
    for scene in formal.SCENES:
        folder = directory / scene
        path = folder / "normal-player-smoke.json"
        note = formal.read(path)
        protected = validate_inputs(scene)
        log = folder / "game.log.gz"
        formal.need(note["passed"] is True and note["exit_code"] == 0 and note["world_loaded"] is True and
                    note["foreground"] and note["personal_state_unchanged"] is True and note["fixture_unchanged"] is True and
                    note["scene"] == scene and note["executable_sha256"] == candidate.digest and
                    all(note[key] == plan[key] for key in ("settings_sha256", "profile_options_sha256", "profile_account_sha256")) and
                    note["route_sha256"] == protected["route_sha256"] and
                    note["save_sha256"] == protected["input_save_sha256"] and set(note["control_keys"]) == allowed and
                    note["log_sha256"] == formal.sha(log), f"Normal-player smoke does not qualify: {folder}")
        with gzip.open(log, "rt", encoding="utf-8", errors="replace") as source:
            observed = observe_smoke(scene, source.read())
        formal.need(observed["passed"] and all(note[key] == value for key, value in observed.items()),
                    f"Incomplete or instrumented normal-player smoke: {folder}")
        receipts[scene] = formal.sha(path)
    return receipts


def verify_for_publish(expected):
    candidate = formal.candidate_for("wip27")
    formal.need(expected == candidate.digest and formal.verify_runtime("nx", **candidate.selector()) == candidate.exe,
                "The explicitly approved WIP27 executable differs from the staged build")
    publisher = load_publisher()
    plan = check_player_layout(candidate, publisher)
    evidence, deltas = reopen_formal(candidate)
    formal.need(all(row["full_replay"]["successful_host_call"] > 0 for row in deltas.values()),
                "A completed formal route does not show a successful-host-call average gain over the pinned full replay")
    smoke = verify_smoke(candidate, plan)
    build_path = HERE / "build.json"
    return HERE, candidate.exe, candidate.digest, build_path.stat().st_mtime_ns, {
        "formal_archive_report_sha256": evidence, "formal_average_deltas_percent": deltas,
        "formal_candidate_build_receipt_sha256": plan["candidate_binary_receipt_sha256"],
        "normal_player_smoke_receipts": smoke, "normal_player_settings_sha256": plan["settings_sha256"],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--formal", action="store_true", help="Re-audit complete scored archives and their visual reviews")
    args = parser.parse_args()
    candidate = formal.candidate_for("wip27")
    formal.need(formal.verify_runtime("nx", **candidate.selector()) == candidate.exe and
                formal.sha(candidate.exe) == candidate.digest, "Staged WIP27 binary changed")
    publisher = load_publisher()
    report = check_player_layout(candidate, publisher)
    report["formal_status"] = {scene: formal.score_states(scene, candidate) for scene in formal.SCENES}
    if args.formal:
        report["formal_archive_report_sha256"], report["formal_average_deltas_percent"] = reopen_formal(candidate)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError) as error:
        raise SystemExit(str(error)) from None
