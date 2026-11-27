"""Stage the verified executable and run frozen save routes with private writable state."""
import argparse
import ctypes
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import threading
import time
import sys
from datetime import datetime, timezone

OUT = Path(__file__).resolve().parent
REPO = OUT.parents[1]
PROJECT = REPO.parents[1]
INSTALL = Path("F:/Games/2X2Navi")
SAVES = PROJECT / "build/benchmark-saves"
# Existing debug foliage cutoffs use >= against the base layer. 255 is above
# every layer of the game's four-cascade shadow map.
STOCK_VISUAL_SETTINGS = dict(CONTACT_SHADOWS="0", SHADOW_SCALE="1", SHADOW_RES="game",
                             SHADOW_RANGE="100", PCSS="0", FOLIAGE_SHADOW_CULL="255",
                             FOLIAGE_SHADOW_VRS="255")
STARTUP_SIZE_SETTINGS = {
    "1440": dict(GAME_ASPECT="16:9", GAME_RES="1440", WINDOW_SIZE="2560x1440", FULLSCREEN="0"),
    "1080": dict(GAME_ASPECT="16:9", GAME_RES="1080", WINDOW_SIZE="1920x1080", FULLSCREEN="0"),
}
STAGE = Path("D:/NX2NaviPrivateDiagnostics/resource-path-game-stage")
sys.path[:0] = [str(OUT.parent), str(PROJECT / "tools"), str(REPO / "tools")]
import reusable_diagnostic_cache
import correctness_reusable_stage
import fg_companion
from terminal_report import graphics_terminal


FAILURE_MARKERS = {
    "image_provenance": ["resource image hold", "resource image producer", "resource image pool receiver", "resource image receiver footprint"],
    "foreign_buffer": ["original raw buffer", "original buffer blocker", "original buffer issued", "original guard writer", "original guard command", "original guard placement", "original guard operand", "required raw storage input"],
    "compute_retained": ["retained compute sample refusal", "required compute sampled source"],
    "sampled_mapping": ["sampled mapping refusal", "sampled mapping proof"],
    "storage_manifest": ["required graphics storage"],
    "compatibility_issue": ["required graphics compatibility issue"],
    "image_alias_capacity": ["image alias capture capacity"],
    "comparison_provider": ["required pool comparison provider"],
    "sampled_layout": ["required sampled image layout"],
}



def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def write(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n")


def tracked_saves(root):
    return {p.relative_to(root).as_posix(): digest(p) for p in sorted(root.rglob("*")) if p.is_file()}

def stage_manifest():
    return OUT / f"{STAGE.name}.json"

def make_stage():
    STAGE.mkdir()
    links = {}
    # The runtime opens game data trees for reads. Everything it can write is private.
    for path in sorted(INSTALL.iterdir()):
        if not path.is_dir() or (path.name not in {"exefs", "romfs", "mods"} and
                                 not path.name.startswith("romfs-patches-")):
            continue
        env = dict(os.environ, FOUNDATION_DIAGNOSTIC_LINK=str(STAGE / path.name),
                   FOUNDATION_DIAGNOSTIC_INPUT=str(path))
        subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
                        "$ErrorActionPreference='Stop'; New-Item -ItemType Junction "
                        "-Path $env:FOUNDATION_DIAGNOSTIC_LINK -Target $env:FOUNDATION_DIAGNOSTIC_INPUT | Out-Null"],
                       env=env, check=True)
        links[path.name] = str(path)
    files = {}
    exact = {"nx2navi.ini", "nx2navi_xlate.exe", "nx2navi_xlate.id", "romfs-index.bin", "romfs-check.json",
             "seed-pipeline-keys.bin", "velocity-pipeline-keys.bin", "compute-used.bin"}
    for path in sorted(INSTALL.iterdir()):
        if path.is_file() and (path.suffix == ".dll" or path.name in exact or
                               path.name.startswith(("pipeline-cache", "pipeline-keys", "shader-answers",
                                                     "shader-prepared", "shader-programs", "shader-warm-"))):
            target = STAGE / path.name
            shutil.copy2(path, target)
            files[path.name] = digest(target)
    seed, cache, shader_seed = reusable_diagnostic_cache.prepare()
    env = dict(os.environ, FOUNDATION_DIAGNOSTIC_LINK=str(STAGE / "shader-cache"),
               FOUNDATION_DIAGNOSTIC_INPUT=str(cache))
    subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
                    "$ErrorActionPreference='Stop'; New-Item -ItemType Junction "
                    "-Path $env:FOUNDATION_DIAGNOSTIC_LINK -Target $env:FOUNDATION_DIAGNOSTIC_INPUT | Out-Null"],
                   env=env, check=True)
    write(stage_manifest(), dict(source=str(INSTALL), stage=str(STAGE),
          asset_links=links, file_sha256=files, shader_cache_seed_sha256=shader_seed))
    print(f"Private stage prepared, {len(files)} native/config/cache files, {len(shader_seed)} shader-cache entries",
          flush=True)


def capture_present_after_shot(pid, shots, cancel, evidence):
    """Ask the game's F8 flight recorder to preserve the ring containing a world-relative guest shot."""
    from ctypes import wintypes

    user32 = ctypes.WinDLL("user32", use_last_error=True)
    user32.GetForegroundWindow.restype = wintypes.HWND
    user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user32.keybd_event.argtypes = [wintypes.BYTE, wintypes.BYTE, wintypes.DWORD, ctypes.c_size_t]
    sampled = set()
    foreground_pid = wintypes.DWORD()
    while not cancel.wait(0.05) and len(evidence) < 10:
        for path in sorted(shots.glob("f*.png")):
            if path.name in sampled:
                continue
            sampled.add(path.name)
            window = user32.GetForegroundWindow()
            if window:
                user32.GetWindowThreadProcessId(window, ctypes.byref(foreground_pid))
            armed = bool(window and foreground_pid.value == pid)
            evidence.append(dict(guest_png=path.name, f8_foreground_game=armed))
            if armed:
                user32.keybd_event(0x77, 0, 0, 0)  # F8 is flight capture only.
                try:
                    cancel.wait(0.75)
                finally:
                    user32.keybd_event(0x77, 0, 2, 0)
            if len(evidence) >= 10:
                return


def pair_captures(pictures, flight):
    """Join guest presents to actual swapchain frame identities recorded by the backend."""
    import csv

    result = {}
    for frame_file in sorted(flight.rglob("frames.tsv")):
        with frame_file.open(encoding="utf-8", errors="replace", newline="") as stream:
            records = csv.DictReader((line for line in stream if not line.startswith("#")), delimiter="\t")
            for row in records:
                if row.get("thumb") != "1":
                    continue
                guest = f"f{int(row['guest_presents']):05d}.png"
                native = frame_file.parent / f"f{int(row['frame']):06d}.png"
                if (pictures / guest).is_file() and native.is_file():
                    result[guest] = native.relative_to(flight).as_posix()
    return result


def correctness_competing():
    from benchmark_processes import competing
    blockers = []
    allowed_bytes = 0
    for pid, name in competing():
        if name.casefold() not in {"clang", "clang.exe", "clang++", "clang++.exe"}:
            blockers.append((pid, name))
            continue
        query = f"Get-CimInstance Win32_Process -Filter 'ProcessId = {int(pid)}' | " \
                "Select-Object CommandLine,PrivatePageCount | ConvertTo-Json -Compress"
        details = subprocess.check_output(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", query],
                                          text=True).strip()
        if not details:
            continue
        proc = json.loads(details)
        cmd = proc.get("CommandLine") or ""
        memory = int(proc.get("PrivatePageCount") or 0)
        checking = "-fsyntax-only" in cmd or ("-fsanitize=undefined" in cmd and re.search(r"\bcheck\.c\b", cmd))
        if not checking or not memory or allowed_bytes + memory > (1 << 30):
            blockers.append((pid, name))
        else:
            allowed_bytes += memory
    return blockers


def recovery_executable(staged, incoming_checksum):
    if not staged.is_file():
        return None
    checksum = digest(staged)
    if checksum == incoming_checksum:
        return None
    for manifest in OUT.parent.glob("*/verified-build.json"):
        found = json.loads(manifest.read_text())
        if found.get("sha256") != checksum or not found.get("exe"):
            continue
        executable = Path(found["exe"])
        if executable.is_file() and digest(executable) == checksum:
            return executable
    return None

TEMPORAL_CASE_SETTINGS = {
    "dlss-post-bloom": {"DLSS_BEFORE_BLOOM": "0"},
    "dlss-pre-bloom": {"DLSS_BEFORE_BLOOM": "1"},
    "ffx-fsr3": {"TAA": "fsr3", "FSR4": "0"},
    "ffx-fsr4": {"TAA": "fsr3", "FSR4": "1"},
}


def run(scene, async_replay, no_pipe_prebuild=False, fg_path="", stock_visuals=False, startup_size="", temporal_case="", image_producer_trace=False):
    import run_game
    from benchmark_menu import MenuGate
    from benchmark_processes import competing

    if ctypes.windll.shell32.IsUserAnAdmin():
        raise RuntimeError("The game harness requires the standard-user desktop")
    verified = json.loads((OUT / "verified-build.json").read_text())
    archive = json.loads((OUT / "checkpoint-verification.json").read_text())
    exe = Path(verified["exe"])
    assert digest(Path(archive["archive"])) == archive["archive_sha256"]
    binary = STAGE / "ocarina.exe"
    if digest(exe) != verified["sha256"] or archive["exe_sha256"] != verified["sha256"]:
        raise RuntimeError("Combined executable/checkpoint identity mismatch")

    # Capture both starting save and live-profile hashes to prove that this scope stayed private.
    source = SAVES / scene
    route = SAVES / f"{scene}-route.txt"
    uid = SAVES / "account.uid"
    save_hashes = tracked_saves(source)
    player_saves = INSTALL / "profile" / "save"
    protected_saves = tracked_saves(player_saves)
    route_hash = digest(route)
    if temporal_case and (fg_path or not stock_visuals):
        raise SystemExit("Temporal backend cases require the independent stock visual profile")
    fg_case, fg_files = ({}, {})
    if fg_path:
        raise ValueError("This harness exercises native game AA with frame generation off")
        fg_case, fg_files = fg_companion.load_case(fg_path, scene, archive, route, uid)
    tag = f"{scene}-{'async' if async_replay else 'sync'}"
    if no_pipe_prebuild:
        tag += "-no-pipe-prebuild"
    if fg_path:
        tag += "-fg-" + fg_path
    if stock_visuals or startup_size:
        tag += "-stock-visuals"
    if startup_size:
        tag += "-" + startup_size
    if temporal_case:
        tag += "-" + temporal_case
    if image_producer_trace:
        tag += "-image-producers"
    tag += "-native-game-aa"
    root = Path(verified["artifact_root"]) / "diagnostic-runs" / tag
    root.mkdir(parents=True)
    profile = root / "profile"
    profile.mkdir()
    lo, hi = struct.unpack("<QQ", uid.read_bytes())
    private_save = profile / "save" / f"{hi:016x}{lo:016x}"
    if fg_path:
        seed = Path(fg_case["profile_seed"])
        assert tracked_saves(seed) == fg_case["profile_seed_sha256"]
        shutil.copytree(seed, profile, dirs_exist_ok=True)
        assert tracked_saves(profile) == fg_case["profile_seed_sha256"]
    else:
        shutil.copyfile(uid, profile / "account.uid")
        shutil.copytree(source, private_save)
    assert tracked_saves(private_save) == save_hashes
    assert digest(profile / "account.uid") == digest(uid)
    pictures = root / "shots"
    pictures.mkdir()
    flight = root / "swapchain-captures"
    settings = dict(DLAA="1", DLSS="performance", TAA="dlss", FRAMEGEN="off", FPS_LIMIT="unlimited",
                    FULLSCREEN="1", REPLAY_ASYNC=str(int(async_replay)), REPLAY_PIPE="0", REPLAY_WORKERS="3",
                    UBO_SNAPSHOT="1", DYN_RES="0", REALTIME="1", VK_PRESENT="immediate",
                    VK_VALIDATION="1", TRACE="perf", PERF_OVERLAY="off", INPUT="none", ASSUME_FOCUS="1",
                    SHOTS="w1-70:7" if scene == "field" else "w1-20:7", SHOTS_DIR=str(pictures),
                    SHOTS_FULL="1", SHADER_CACHE=str(STAGE / "shader-cache"))
    if image_producer_trace:
        settings["IMAGE_PRODUCER_TRACE"] = "1"
    settings.update(FLIGHT="1", FLIGHT_FRAMES="64", FLIGHT_THUMBS="1", FLIGHT_SPIKE_MS="0",
                    FLIGHT_EVERY="0", FLIGHT_AT=(
                        "1800,1940,1960,1980,2050,2110,2240,2280,2320,2450,2700" if scene == "field" else
                        "1800,1832,1850,1980,2050,2110,2240,2280,2320,2450,2700"),
                    FLIGHT_DIR=str(flight))
    if no_pipe_prebuild:
        settings["PIPE_PREBUILD"] = "0"
    if fg_path:
        settings.update(fg_case["settings"])
    if stock_visuals or startup_size:
        settings.update(STOCK_VISUAL_SETTINGS)
    if startup_size:
        settings.update(STARTUP_SIZE_SETTINGS[startup_size])
        settings["LOG_RT_SIZES"] = "1"
    if temporal_case:
        settings.update(TEMPORAL_CASE_SETTINGS[temporal_case])
        settings["LOG_RT_SIZES"] = "1"
    if fg_path:
        settings["PRESENT_TIMING"] = str(root / "delivery.tsv")
    settings.update(DLAA="0", FSR4="0", FSR4_FG="0", AA="game", FRAMEGEN="off",
                    UPSCALER="bilinear", RENDER_SCALE="game", SCENE_SHARE="0",
                    GAME_ASPECT="window", GAME_RES="1440", WINDOW_SIZE="3440x1440",
                    LOG_RT_SIZES="1")
    for inactive in ("DLSS", "TAA", "DYN_RES"):
        settings.pop(inactive, None)
    log = root / "game.log"
    seconds = 71 if scene == "field" else 21
    argv = [str(binary), "--profile", str(profile), "--seconds", str(seconds)]
    env = {k: v for k, v in os.environ.items() if not k.startswith("NX2NAVI_")}
    env.update({"NX2NAVI_" + k: v for k, v in settings.items()})
    meta = dict(scene=scene, source_head=archive["head"], executable_sha256=verified["sha256"],
                checkpoint_sha256=archive["archive_sha256"], stage_sha256=digest(stage_manifest()),
                route_sha256=route_hash, input_save_sha256=save_hashes, account_uid_sha256=digest(uid),
                settings=settings, arguments=argv, started=datetime.now(timezone.utc).isoformat(),
                input_cache=f"staged copy ({len(list(root.parent.iterdir()))-1} prior diagnostic routes)")
    if temporal_case:
        meta["temporal_case"] = temporal_case
    if fg_path:
        meta["paired_fg"] = dict(case=fg_path, sdk_proof=fg_case["sdk_proof"],
                                 sdk_proof_sha256=fg_case["sdk_proof_sha256"],
                                 staged_dlls={path.name: checksum for path, checksum in fg_files.items()})
    manifest = root / "run.json"
    write(manifest, meta)
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    lock = run_game.take_gpu_lock(STAGE)
    gate = None
    process = None
    cache = None
    capture_cancel = threading.Event()
    capture_events = []
    capture_thread = None
    sdk_restore = {}
    try:
        others = correctness_competing()
        if others:
            raise RuntimeError(f"Game or build already running: {others}")
        seed, cache, expected = reusable_diagnostic_cache.prepare()
        definition = json.loads(stage_manifest().read_text())
        assert expected == definition["shader_cache_seed_sha256"]
        prior = recovery_executable(binary, verified["sha256"])
        stage_evidence = root / "reusable-stage-restore"
        stage_evidence.mkdir()
        assert correctness_reusable_stage.prepare_locked(
            definition, cache, exe, verified["sha256"], stage_evidence, prior_executable=prior) == binary
        meta["reusable_shader_cache"] = reusable_diagnostic_cache.reset(seed, cache, expected, root / "prior-cache-changes")
        if fg_path:
            fg_companion.install_locked(fg_files, STAGE, root / "prior-shared-stage-sdk", sdk_restore)
        gate = MenuGate(route, log)
        env["NX2NAVI_INPUT_SCRIPT"] = gate.path
        with log.open("wb") as output:
            process = subprocess.Popen(argv, cwd=STAGE, env=env, stdout=output, stderr=subprocess.STDOUT)
            gate.pid = process.pid
            capture_thread = threading.Thread(target=capture_present_after_shot,
                                              args=(process.pid, pictures, capture_cancel, capture_events), daemon=True)
            capture_thread.start()
            wall_limit = 275
            try:
                meta["exit_code"] = process.wait(timeout=wall_limit)
            except subprocess.TimeoutExpired:
                with log.open("rb") as progress:
                    active_frames = any(b"world clock starts at present" in line or b"perf: slow frame" in line
                                       for line in progress)
                if active_frames and time.time() - log.stat().st_mtime < 45:
                    extra = 180
                    wall_limit += extra
                    meta["progress_extension_seconds"] = extra
                    print(f"{tag}: recent frame activity, allowing up to {extra}s for active frames and movement", flush=True)
                    progress_deadline = time.monotonic() + extra
                    while process.poll() is None and time.monotonic() < progress_deadline:
                        try:
                            meta["exit_code"] = process.wait(timeout=min(30, max(0, progress_deadline-time.monotonic())))
                        except subprocess.TimeoutExpired:
                            if time.time() - log.stat().st_mtime > 45:
                                break
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=20)
                    meta["exit_code"], meta["wall_limit"] = 124, wall_limit
                elif "exit_code" not in meta:
                    meta["exit_code"] = process.returncode
        capture_cancel.set()
        capture_thread.join(timeout=1)
        meta["capture_requests"] = capture_events
        meta["paired_capture_ids"] = pair_captures(pictures, flight)
        meta["menu_gate"] = gate.note
        meta["other_processes_at_exit"] = competing()
        lines = log.read_text(errors="replace").splitlines()
        match = re.compile(r"world clock starts|movement-start|movement-end|NX2NAVI_REPLAY_ASYNC|"
                           r"VK_LAYER_KHRONOS_validation|Vulkan validation|VUID-|FATAL|lost the GPU|"
                           r"resource-core: source observations|resource writer census|CPU results transferred|resource budget: frame|resource budget last refusal|boot stage, after|vk_pipeline: prewarm:"
                           r"probe graphics|graphics sample revalidation|required graphics sample|source provider|source permission|source refresh|graphics source receipt|graphics source proof|graphics prepared|graphics preparation failed|required dispatch input|required compute storage|required compute sampled|probe GPA|ASTC snapshot trace|ordered GPA prefix|ordered GPA producer|canonical source|refused source current blocker|required texture source read was refused|flight: dump|required .* history is unavailable|"
                           r"presentation: Streamline|presentation: HUD source|dlssg: config|"
                           r"before bloom on|tonemapped at output size|dlss|FSR 3\\.1|FSR 4|fidelityfx|temporal inputs|motion snapshot|"
                           r"vk_gpa: [0-9]|vk_usnap:|ubo snap|uniform snap|"
                           r"read back|shadow writeback|writers pending|save loaded|seconds of game time|"
                           r"scene: .* (loads|settled)|texture pool: an area load|slow frame .*replay",
                           flags=re.IGNORECASE)
        terminal = graphics_terminal(lines, FAILURE_MARKERS)
        if terminal:
            path = root / "graphics-terminal.json"
            write(path, terminal)
            meta["graphics_terminal_sha256"] = digest(path)
            meta["graphics_terminal"] = {key: value for key, value in terminal.items() if key != "context"}
        receipt_lines = {entry["line"] for entries in (terminal or {}).get("failure_receipts", {}).values()
                         for entry in entries}
        selected = [line for i, line in enumerate(lines, 1) if match.search(line) or i in receipt_lines]
        (root / "correctness-lines.log").write_text("\n".join(selected) + "\n", encoding="utf-8")
        meta["world_loaded"] = any("world clock starts at present" in line for line in lines)
        if terminal or any("required renderer resource is unavailable" in line for line in lines):
            meta["game_outcome"] = "required rendering resource unavailable"
        elif meta["exit_code"] == 124:
            meta["game_outcome"] = "wall timeout"
        elif any("lost the GPU" in line for line in lines):
            meta["game_outcome"] = "device lost"
        elif meta["exit_code"]:
            meta["game_outcome"] = "game exited with an error"
        elif not meta["world_loaded"]:
            meta["game_outcome"] = "no playable world clock"
        else:
            meta["game_outcome"] = "gameplay reached"
        if fg_path and (root / "delivery.tsv").is_file():
            meta["host_present_delivery_sha256"] = digest(root / "delivery.tsv")
        meta["capture_sha256"] = tracked_saves(pictures)
        meta["swapchain_capture_sha256"] = {
            path.relative_to(flight).as_posix(): digest(path) for path in sorted(flight.rglob("*.png"))
        }
        meta["save_inputs_unchanged"] = tracked_saves(source) == save_hashes and digest(route) == route_hash
        meta["player_save_unchanged"] = tracked_saves(player_saves) == protected_saves
        meta["player_ini_unchanged"] = digest(INSTALL / "nx2navi.ini") == json.loads(
            stage_manifest().read_text())["file_sha256"]["nx2navi.ini"]
        with log.open("rb") as raw, gzip.open(root / "game.log.gz", "wb") as zipped:
            shutil.copyfileobj(raw, zipped)
        meta["verified_executable_unchanged"] = digest(binary) == digest(exe) == verified["sha256"]
        with gzip.open(root / "game.log.gz", "rb") as zipped:
            meta["compressed_log_verified"] = hashlib.file_digest(zipped, "sha256").hexdigest() == digest(log)
        if meta["compressed_log_verified"]:
            log.unlink()
        print(f"{tag}: exit={meta['exit_code']}, world={meta['world_loaded']}, screenshots={len(meta['capture_sha256'])}",
              flush=True)
    finally:
        capture_cancel.set()
        if capture_thread is not None and capture_thread.is_alive():
            capture_thread.join(timeout=1)
        if gate:
            gate.cancel.set()
        try:
            if cache is not None and (process is None or process.poll() is not None):
                reusable_diagnostic_cache.save_changes(cache, expected, root / "shader-cache-changes")
        finally:
            try:
                if sdk_restore and (process is None or process.poll() is not None):
                    fg_companion.restore_locked(sdk_restore)
            finally:
                run_game.release_gpu_lock(lock)
        if (process is None or process.poll() is not None) and profile.resolve().parent == root.resolve() and not profile.is_symlink() and not profile.is_junction():
            if not any(path.is_symlink() or path.is_junction() for path in profile.rglob("*")):
                shutil.rmtree(profile)
                meta["private_profile_removed"] = True
        meta["ended"] = datetime.now(timezone.utc).isoformat()
        write(manifest, meta)
    if meta["exit_code"] or not meta["world_loaded"] or not meta["capture_sha256"] or not meta["verified_executable_unchanged"]:
        raise SystemExit(1)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["stage", "field", "kokiri"])
    parser.add_argument("--async-replay", action="store_true")
    parser.add_argument("--no-pipe-prebuild", action="store_true")
    parser.add_argument("--fg-path", choices=["direct", "split"])
    parser.add_argument("--stock-visuals", action="store_true")
    parser.add_argument("--startup-size", choices=sorted(STARTUP_SIZE_SETTINGS))
    parser.add_argument("--temporal-case", choices=sorted(TEMPORAL_CASE_SETTINGS))
    parser.add_argument("--separate-sync-stage", action="store_true")
    parser.add_argument("--separate-async-stage", action="store_true")
    parser.add_argument("--image-producer-trace", action="store_true")
    args = parser.parse_args()
    if args.separate_sync_stage:
        STAGE = OUT / "diagnostic-stage-sync"
    if args.separate_async_stage:
        STAGE = OUT / "diagnostic-stage-async"
    if args.action == "stage":
        make_stage()
    else:
        run(args.action, args.async_replay, args.no_pipe_prebuild, args.fg_path,
            args.stock_visuals, args.startup_size, args.temporal_case, args.image_producer_trace)



