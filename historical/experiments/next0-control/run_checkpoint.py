"""Run a frozen executable against the matched saves and settings."""
import argparse
import ctypes
import gzip
import json
import math
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time
from threading import Event, Thread

HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
STAGE = HERE / "stage"
sys.path[:0] = [str(MATCH), str(MATCH / "ordered-successor")]
import match_run as runner
from bench_formal import watch_attempt
from frame_capture import read_frames
from match_score import distribution

PINS = {
    "next0-diagnostic": "e7d0435138f679566bf2ae462123fedf393f42faee376f77b475bc42d43efa89",
    "next0-production": "e37b55a411b5633198972188447f672063d033f3f6b389fbefeeecb26ff2560e",
    "wip27": "7d0295a4a3ac897f03dec25c4daccf2f1680990ba65638b725656a6b57b4d324",
}


def run(scene, arm, label, sensor, serial=False, profile_owner=False, minimal=False,
        paired_exe=None, paired_sha=None):
    formal_control = arm == "wip27" and minimal
    stage = runner.NX if formal_control else STAGE
    exe = stage / ("ocarina-resource-lookup.exe" if formal_control else arm + ".exe")
    need = runner.need
    need(runner.sha(exe) == PINS[arm], "Wrong frozen executable")
    if paired_exe is not None:
        need(scene == "kokiri" and sensor and minimal and not (serial or profile_owner),
             "Paired capture requires the native recorder and unmodified worker settings")
        need(paired_exe.parent.resolve() == stage.resolve() and paired_exe.name.startswith("paired-"),
             "Paired executable must be staged alongside the verified control")
        need(runner.sha(paired_exe) == paired_sha, "Paired executable differs from its build receipt")
        exe = paired_exe.resolve()
    ini = runner.sha(stage / "nx2navi.ini")
    need(ini == runner.sha(runner.SETTINGS / "nx2navi.ini"), "Mismatched settings")
    need(not ctypes.windll.shell32.IsUserAnAdmin(), "Use the standard desktop account")
    need(not runner.active_processes(), "Another game or build is active")
    if formal_control or paired_exe is not None:
        # Both markers can prevent the full pipeline prebuild used by the scored control.
        cache = stage / "pipeline-cache"
        need(not (cache / "pipeline-prewarm-running.txt").exists(),
             "An interrupted prebuild marker would change this control's startup.")
        skip = cache / "pipeline-prewarm-skip.txt"
        if skip.exists():
            need("10de:2b85:9b438000" not in skip.read_text().splitlines(),
                 "Pipeline prebuild is disabled for the scored control's GPU and driver.")
    fixture = runner.validate_inputs(scene)
    before = runner.personal_state()
    memory = {"before_mib": runner.require_start_commit(28416)}
    folder = HERE / "runs" / arm / scene / label
    folder.mkdir(parents=True, exist_ok=False)
    log = folder / "game.log"
    note = dict(scene=scene, arm=arm, label=label, exe_sha256=paired_sha or PINS[arm], settings_sha256=ini,
                route_sha256=fixture["route_sha256"], save_sha256=fixture["input_save_sha256"])
    if paired_exe is not None:
        note["base_exe_sha256"] = PINS[arm]
    try:
        with tempfile.TemporaryDirectory(dir=runner.HERE / "scratch", prefix="checkpoint-") as tmp:
            profile = Path(tmp) / "profile"
            runner.stage_profile(scene, "nx", profile)
            gate = runner.MenuGate(runner.SAVES / (scene + "-route.txt"), log)
            env = {k:v for k,v in os.environ.items() if not k.startswith(("NX2NAVI_", "HOS_", "RX_", "VK_LAYER_", "VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_", "VK_ADD_LAYER_PATH"))}
            # The old debug command parser copies its input into a 2048-byte buffer.
            # Cover the faster checkpoint's full walk without truncating the last observation.
            tick_end, tick_step = (4500,30) if scene == "kokiri" else (14500,94)
            if arm == "wip27":
                tick_end, tick_step = (runner.END[scene]+2)*60,30
            positions = ";".join(f"{i}:text p" for i in range(1,tick_end,tick_step))
            need(len(positions.encode()) < 2048, "Position command truncation")
            env.update(NX2NAVI_INPUT_SCRIPT=gate.path, NX2NAVI_INPUT="none", NX2NAVI_ASSUME_FOCUS="1",
                NX2NAVI_SHADER_CACHE=str(stage / "shader-cache"), NX2NAVI_PIPE_PREBUILD="1",
                NX2NAVI_PREWARM_FULL="1", NX2NAVI_TRACE="perf", NX2NAVI_PERF_SLOW_MS="16",
                NX2NAVI_DBG_TEST=positions)
            if serial:
                env["NX2NAVI_REPLAY_WORKERS"] = "0"
            if profile_owner:
                env.update(NX2NAVI_PROFILE=str(folder/"replay.profile"),NX2NAVI_PROFILE_REPLAY="1",
                    NX2NAVI_PROFILE_CHAINS="1",NX2NAVI_PROFILE_FRAMES=f"w5-{runner.END[scene]}")
            if arm == "next0-diagnostic":
                env["NX2NAVI_FRAME_CAPTURE"] = str(folder / "frames.bin")
            if arm == "wip27" and not minimal:
                env.update(NX2NAVI_ROUTE_CADENCE=str(folder / "cadence.bin"), NX2NAVI_ROUTE_CADENCE_GPU="1",
                    NX2NAVI_ROUTE_CADENCE_WORK="1", NX2NAVI_WRITER_PREFIX_TRACE="1",
                    NX2NAVI_ROUTE_CADENCE_WAITS=str(folder / "waits.bin"))
            if sensor:
                env["NX2NAVI_PRESENT_TIMING"] = str(folder/"delivery.tsv")
            if paired_exe is not None:
                env["NX2NAVI_PAIRED_GUEST_TRACE"] = str(folder/"guest-trace.bin")
            note["environment"] = {k:v for k,v in env.items() if k.startswith(("NX2NAVI_", "VK_"))}
            cmd = [str(exe), "--profile", str(profile), "--seconds", str(runner.END[scene]+(1 if formal_control else 3))]
            stop = Event()
            watcher = Thread(target=watch_attempt,args=(folder,exe,stop),daemon=True)
            lock = runner.take_gpu_lock(stage)
            try:
                watcher.start()
                with log.open("wb") as out, runner.foreground_launch(cmd,cwd=stage,env=env,stdout=out,stderr=subprocess.STDOUT) as proc:
                    gate.pid = proc.pid
                    focused = False
                    competitors = []
                    def poll():
                        nonlocal focused
                        if (formal_control or paired_exe is not None) and "startup_prebuild" not in note:
                            from qualify import startup
                            with log.open("rb") as boot_log:
                                boot = boot_log.read(2 * 1024 * 1024).decode(errors="replace")
                            if "boot: guest starts" in boot:
                                status = startup(boot)
                                if not (status["completed_without_failed_or_outstanding"] and
                                        (status["driver_cache_hits"] or [0])[0]):
                                    proc.terminate()
                                    raise RuntimeError("Startup prebuild failed the warm control before movement")
                                note["startup_prebuild"] = status
                                print("Confirmed full startup prebuild before movement:", status["built"],
                                      "built,", status["driver_cache_hits"][0], "driver cache hits", flush=True)
                        if not focused and runner.game_window(proc.pid):
                            focused = runner.focus(proc.pid)
                        found = runner.active_processes(proc.pid)
                        if found:
                            competitors.append((time.perf_counter_ns(), found))
                    note["exit_code"] = runner.wait_with_commit_guard(proc,1500,memory,on_poll=poll)
                    note.update(foreground=bool(focused), competitors=competitors, menu_gate=gate.note)
            finally:
                gate.cancel.set()
                stop.set()
                watcher.join()
                runner.release_gpu_lock(lock)
        need(note["exit_code"] == 0 and note["foreground"], "Game exit or foreground failed")
        content = runner.archived_log_text(log)
        marks = re.findall(r"segment: '(movement-(?:start|end))' starts at frame (\d+)", content)
        if not marks:
            marks = re.findall(r"route cadence marker: (movement-(?:start|end)) frame=(\d+)", content)
        need([v[0] for v in marks] == ["movement-start","movement-end"], "Missing route marks")
        first, last = (int(v[1]) for v in marks)
        note["frames"] = [first,last]
        if arm == "next0-diagnostic":
            rows = [r for r in read_frames(folder/"frames.bin") if first < r.frame <= last]
            need(len(rows) == last-first, "Application sample gap")
            note["application"] = distribution([r.interval_ns for r in rows])
        if arm == "wip27" and not minimal:
            note["metrics"] = runner.nx_score(scene, content, folder/"cadence.bin")
        note["positions"] = [list(map(float,p)) for p in re.findall(r'debug: tick \d+: p = .*?; player ([-\d.]+) ([-\d.]+) ([-\d.]+)',content)]
        need(len(note["positions"]) >= 2, "Missing movement positions")
        note["displacement_m"] = math.dist(note["positions"][0],note["positions"][-1])
        note["graphics"] = [l for l in content.splitlines() if re.search(r"(swapchain|DLSS.*(?:preset|quality|output)|anisotrop|library reuse: terminal|prewarm: \d+ records)",l,re.I)][:45]
        note["route_complete"] = True
        print(scene, arm, label, note.get("application",{}).get("average_fps"), "FPS (application), movement", round(note["displacement_m"],1),"m",flush=True)
    except BaseException as e:
        note["error"] = repr(e)
        raise
    finally:
        note["personal_files_unchanged"] = before == runner.personal_state()
        note["saves_verified"] = runner.validate_inputs(scene)["input_save_sha256"] == fixture["input_save_sha256"]
        (folder/"run.json").write_text(json.dumps(note,indent=2))
        for name in ("game.log","frames.bin","cadence.bin","cadence.bin.skips","waits.bin","delivery.tsv","replay.profile","guest-trace.bin"):
            if (folder/name).is_file():
                runner.archive_log(folder/name)
        need(note["personal_files_unchanged"] and note["saves_verified"], "Protected files changed")


if __name__ == "__main__":
    p=argparse.ArgumentParser()
    p.add_argument("arm",choices=PINS)
    p.add_argument("scene",choices=runner.END)
    p.add_argument("label")
    p.add_argument("--sensor",action="store_true")
    p.add_argument("--serial",action="store_true")
    p.add_argument("--profile-owner",action="store_true")
    p.add_argument("--minimal",action="store_true",help="WIP27 control using only the common native delivery recorder")
    p.add_argument("--paired-exe",type=Path)
    p.add_argument("--paired-sha")
    a=p.parse_args()
    if not re.fullmatch(r"[a-z0-9-]+",a.label):
        p.error("Invalid attempt name")
    if bool(a.paired_exe) != bool(a.paired_sha):
        p.error("Supply both paired executable and expected hash")
    run(a.scene,a.arm,a.label,a.sensor,a.serial,a.profile_owner,a.minimal,a.paired_exe,a.paired_sha)
