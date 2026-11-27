"""Run a separately authorized WIP27 smoke test in a private copy of the desktop layout."""

import argparse
import ctypes
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from player_handoff import HERE, check_player_layout, formal, load_publisher, observe_smoke
from match_run import active_processes, archive_log, focus, foreground_launch, game_window, MenuGate
from match_run import release_gpu_lock, require_start_commit, take_gpu_lock, wait_with_commit_guard
from match_score import END, SAVES, inventory, stage_profile, validate_inputs


def smoke_root(candidate):
    return HERE / f"player-smoke-{candidate.digest[:16]}"


def launch_layout(candidate, publisher, plan):
    root = smoke_root(candidate)
    layout = root / "player"
    active = Path(plan["shortcut_settings_source"]).parent
    junctions = {name: path for name, path in plan["asset_roots"].items() if name != "shader-cache"}
    if not layout.exists():
        root.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="layout-", dir=root) as scratch:
            staged = Path(scratch) / "player"
            staged.mkdir()
            for name in (*publisher["SUPPORT"], "nx2navi.ini"):
                shutil.copyfile(active / name, staged / name)
            os.link(candidate.exe, staged / "ocarina.exe")
            publisher["powershell"]("$map=ConvertFrom-Json $env:LATEST_LINKS; foreach($entry in $map.psobject.Properties) "
                                    "{ New-Item -ItemType Junction -Path $entry.Name -Target $entry.Value | Out-Null }",
                                    links=json.dumps({str(staged / name): path for name, path in junctions.items()}))
            shaders = staged / "shader-cache"
            shaders.mkdir()
            shutil.copyfile(active / "shader-cache/shader-cache.pack", shaders / "shader-cache.pack")
            pipeline = staged / "pipeline-cache"
            pipeline.mkdir()
            for name in publisher["CACHE_INPUTS"]:
                shutil.copyfile(publisher["ROOT"] / "pipeline-cache" / name, pipeline / name)
            os.replace(staged, layout)
    formal.need(formal.sha(layout / "ocarina.exe") == candidate.digest and
                formal.sha(layout / "nx2navi.ini") == plan["settings_sha256"], "Private normal layout changed")
    formal.need(all((layout / name).resolve(strict=True) == Path(path) for name, path in junctions.items()),
                "Private layout asset junction changed")
    formal.need(not (layout / "shader-cache").is_junction() and not (layout / "pipeline-cache").is_junction(),
                "Private caches must live with the private layout")
    publisher["inspect_dependencies"](layout / "ocarina.exe")
    return layout


def competing_games(pid=0):
    # This check verifies movement without measuring timing. CPU builds can coexist.
    compilers = {"ninja.exe", "clang.exe", "clang++.exe", "clang-20.exe", "clang-21.exe",
                 "clang-22.exe", "ld.lld.exe", "lld-link.exe"}
    return [(other, name) for other, name in active_processes(pid) if name.lower() not in compilers]


def run_smoke(scene, candidate, publisher, plan):
    formal.need(not ctypes.windll.shell32.IsUserAnAdmin(), "Use the standard-user desktop")
    games = competing_games()
    formal.need(not games, f"Another game is already running: {games}")
    layout = launch_layout(candidate, publisher, plan)
    folder = smoke_root(candidate) / scene
    if folder.is_dir():
        previous = folder / "normal-player-smoke.json"
        formal.need(previous.is_file() and json.loads(previous.read_bytes()).get("passed") is False,
                    f"Existing player check must be preserved: {folder}")
        rejected = next(folder.with_name(f"{scene}-rejected-{index}") for index in range(1, 100)
                        if not folder.with_name(f"{scene}-rejected-{index}").exists())
        folder.rename(rejected)
    folder.mkdir(exist_ok=False)
    log = folder / "game.log"
    before = inventory(Path(plan["profile"]))
    protected = validate_inputs(scene)
    note = dict(scene=scene, executable_sha256=candidate.digest, settings_sha256=plan["settings_sha256"],
                profile_options_sha256=plan["profile_options_sha256"], profile_account_sha256=plan["profile_account_sha256"],
                route_sha256=protected["route_sha256"], save_sha256=protected["input_save_sha256"], passed=False)
    try:
        with tempfile.TemporaryDirectory(prefix="profile-", dir=folder) as temp:
            profile = Path(temp) / "profile"
            private_account = stage_profile(scene, "nx", profile)
            installed_account = publisher["account"](Path(plan["profile"]))
            for name, field in (("account.sav", "profile_account_sha256"), ("option.sav", "profile_options_sha256")):
                shutil.copyfile(installed_account / name, private_account / name)
                formal.need(formal.sha(private_account / name) == plan[field], f"Player profile options changed: {name}")
            gate = MenuGate(SAVES / f"{scene}-route.txt", log)
            env = {key: value for key, value in os.environ.items() if not key.upper().startswith("NX2NAVI_")}
            overrides = dict(NX2NAVI_INPUT_SCRIPT=gate.path, NX2NAVI_INPUT="none", NX2NAVI_ASSUME_FOCUS="1",
                             NX2NAVI_PIPELINE_CACHE=str(layout / "pipeline-cache/pipeline-cache.bin"),
                             NX2NAVI_SHADER_CACHE=str(layout / "shader-cache"),
                             NX2NAVI_DBG_TEST=";".join(f"{n}:text p" for n in range(1, (END[scene] + 2) * 60, 30)))
            env.update(overrides)
            note["control_keys"] = sorted(overrides)
            memory = {"before_mib": require_start_commit(28416)}
            lock = take_gpu_lock(layout)
            try:
                with log.open("wb") as output, foreground_launch(
                        [str(layout / "ocarina.exe"), "--profile", str(profile), "--seconds", str(END[scene] + 1)],
                        cwd=layout, env=env, stdout=output, stderr=subprocess.STDOUT) as proc:
                    gate.pid = proc.pid

                    def poll():
                        if not note.get("foreground") and game_window(proc.pid):
                            note["foreground"] = focus(proc.pid)
                        games = competing_games(proc.pid)
                        formal.need(not games, f"Second game during protected player playback: {games}")

                    note["exit_code"] = wait_with_commit_guard(proc, 1500, memory, on_poll=poll)
            finally:
                gate.cancel.set()
                release_gpu_lock(lock)
        note.update(observe_smoke(scene, log.read_text(errors="replace")))
        note["passed"] = bool(note["passed"] and note["exit_code"] == 0 and note.get("foreground"))
    finally:
        note["personal_state_unchanged"] = (before == inventory(Path(plan["profile"])) and
                                           formal.sha(Path(plan["shortcut_settings_source"])) == plan["settings_sha256"])
        note["fixture_unchanged"] = validate_inputs(scene) == protected
        if log.is_file():
            archive_log(log)
            note["log_sha256"] = formal.sha(folder / "game.log.gz")
        note["passed"] = note["passed"] and note["personal_state_unchanged"] and note["fixture_unchanged"]
        formal.write_new(folder / "normal-player-smoke.json", note)
    formal.need(note["passed"], f"Protected normal player smoke did not pass: {folder}")
    print(folder / "normal-player-smoke.json")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scene", choices=formal.SCENES)
    args = parser.parse_args()
    candidate = formal.candidate_for("wip27")
    publisher = load_publisher()
    run_smoke(args.scene, candidate, publisher, check_player_layout(candidate, publisher))


if __name__ == "__main__":
    main()
