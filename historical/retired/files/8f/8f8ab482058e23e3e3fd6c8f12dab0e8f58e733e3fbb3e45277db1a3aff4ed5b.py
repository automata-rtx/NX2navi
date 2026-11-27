"""Run the verified Vulkan execution probe with private writable state."""
import argparse
import ctypes
import json
import os
import re
from pathlib import Path
import shutil
import subprocess
import sys
from datetime import datetime, timezone
sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_correctness import digest, tracked_saves, write, OUT, INSTALL, PROJECT
import run_game
from benchmark_processes import competing

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--disable-ngx", action="store_true")
parser.add_argument("--present-only", action="store_true")
parser.add_argument("--bc-only", action="store_true")
parser.add_argument("--sample-only", action="store_true")
parser.add_argument("--pool-only", action="store_true")
parser.add_argument("--pool-finite", action="store_true")
parser.add_argument("--meshfb", action="store_true")
parser.add_argument("--meshfb-negative", action="store_true")
parser.add_argument("--meshfb-storage-phases", action="store_true")
parser.add_argument("--meshfb-task-pointer", action="store_true")
parser.add_argument("--byte-index", action="store_true")
parser.add_argument("--pooled-dispatch", action="store_true")
parser.add_argument("--device-pointer-table", action="store_true")
parser.add_argument("--shader-pointer-table", action="store_true")
parser.add_argument("--current-image-alias", type=int, choices=range(1, 24), default=0)
parser.add_argument("--graphics-device-pointer", action="store_true")
parser.add_argument("--required-fallbacks", action="store_true")
parser.add_argument("--pinned-b2t", action="store_true")
parser.add_argument("--ordered-t2t", action="store_true")
parser.add_argument("--storage-first-write", action="store_true")
parser.add_argument("--storage-dirty-write", action="store_true")
parser.add_argument("--storage-write-plan", action="store_true")
parser.add_argument("--input-stage-root", type=Path)
parser.add_argument("--attempt-label", default="")
options = parser.parse_args()
disable_ngx = options.disable_ngx
modes = (
    ("storage-dirty-write", options.storage_dirty_write, "PROBE_STORAGE_DIRTY_WRITE", "probe-vkexec: dirty storage selected one exact CPU refresh"),
    ("present-only", options.present_only, "PROBE_PRESENT_ONLY", "probe-vkexec: present-only passed"),
    ("bc", options.bc_only, "PROBE_BC_PASS", "probe-vkexec: ordered BC pass passed"),
    ("sample", options.sample_only, "PROBE_SAMPLE_RESTORE", "probe-vkexec: ordered sample restore passed"),
    ("pool", options.pool_only, "PROBE_POOL_RESTORE", "probe-vkexec: ordered pool restore passed"),
    ("pool-finite", options.pool_finite, "PROBE_POOL_FINITE", "probe-vkexec: ordered pool restore passed"),
    ("pooled-dispatch", options.pooled_dispatch, "PROBE_POOL_DISPATCH", "probe-vkexec: ordered pooled compute passed"),
    ("current-image-alias-" + str(options.current_image_alias), options.current_image_alias, "PROBE_CURRENT_IMAGE_ALIAS",
     "probe-vkexec: current image alias passed"),
    ("graphics-device-pointer", options.graphics_device_pointer, "PROBE_GRAPHICS_DEVICE_POINTER",
     "probe-vkexec: ordered graphics device pointer passed"),
    ("shader-pointer-table", options.shader_pointer_table, "PROBE_DEVICE_POINTER_TABLE",
     "two shader-written table words selected two issued SSBOs"),
    ("device-pointer-table", options.device_pointer_table, "PROBE_DEVICE_POINTER_TABLE",
     "probe-vkexec: ordered device pointer table passed"),
    ("fallbacks", options.required_fallbacks, "PROBE_REQUIRED_FALLBACKS", "probe-vkexec: required typed fallbacks passed"),
    ("pinned-b2t", options.pinned_b2t, "PROBE_PINNED_B2T", "probe-vkexec: ordered pinned B2T passed"),
    ("ordered-t2t", options.ordered_t2t, "PROBE_ORDERED_T2T", "probe-vkexec: ordered T2T passed"),
    ("storage-first-write", options.storage_first_write, "PROBE_STORAGE_FIRST_WRITE",
     "probe-vkexec: ordered storage first write passed"),
    ("storage-write-plan", options.storage_write_plan, "PROBE_STORAGE_WRITE_PLAN",
     "probe-vkexec: ordered storage write plan passed"),
    ("meshfb", options.meshfb, "MESH", "scalar+bitmap known-unhanded scene"),
    ("meshfb-storage-phases", options.meshfb_storage_phases, "PROBE_MFB_STORAGE_PHASES", "probe-meshfb: passed"),
    ("meshfb-task-pointer", options.meshfb_task_pointer, "PROBE_MFB_TASK_POINTER", "probe-meshfb: passed"),
    ("meshfb-negative", options.meshfb_negative, "MESH", "required mesh fallback capacity exceeded at scene"),
    ("byte-index", options.byte_index, "PROBE_BYTE_INDEX", "retained widened U8 passed"),
)
requested = [record for record in modes if record[1]]
if len(requested) > 1:
    raise SystemExit("Choose one probe mode")
mode, _, knob, pass_line = requested[0] if requested else ("", False, "", "probe-vkexec: passed")
suffix = ("-" + mode if mode else "") + ("-without-ngx" if disable_ngx else "")
if options.attempt_label:
    if not re.fullmatch(r"[a-z0-9-]{1,24}", options.attempt_label):
        raise SystemExit("Invalid diagnostic attempt label")
    suffix += "-" + options.attempt_label
source_root = options.input_stage_root or OUT

if ctypes.windll.shell32.IsUserAnAdmin():
    raise RuntimeError("The probe uses the standard-user desktop")
verified = json.loads((OUT / "verified-build.json").read_text())
archive = json.loads((OUT / "checkpoint-verification.json").read_text())
if not mode:
    CENSUS = json.loads((OUT / "probe-census.json").read_text())
    census_dir = Path(CENSUS["compatibility_lookup_directory"])
    assert all(digest(census_dir / name) == sha for name, sha in CENSUS["data_files"].items())
exe = Path(verified["exe"])
assert digest(exe) == verified["sha256"] == archive["exe_sha256"]
assert digest(Path(archive["archive"])) == archive["archive_sha256"]
private_root = Path("D:/NX2NaviPrivateDiagnostics/resource-path-native")
private_root.mkdir(exist_ok=True)
assert private_root.resolve(strict=True) == private_root and not private_root.is_junction()
stage = private_root / (verified["sha256"][:16] + suffix)
legacy_stage_manifest = source_root / "diagnostic-stage.json"
if legacy_stage_manifest.is_file():
    baseline = json.loads(legacy_stage_manifest.read_text())
    stage_seed = source_root / "diagnostic-stage"
else:
    baseline = json.loads((source_root / "resource-path-game-stage.json").read_text())
    stage_seed = Path(baseline["stage"])
    assert stage_seed == Path("D:/NX2NaviPrivateDiagnostics/resource-path-game-stage")
    assert stage_seed.resolve(strict=True) == stage_seed and not stage_seed.is_junction()
stage.mkdir()
files = {}
for name, sha in baseline["file_sha256"].items():
    if disable_ngx and name.lower().startswith(("nvngx", "nx2navi_dlssg", "sl.")):
        continue
    if name.lower().endswith(".dll") or name in {"nx2navi.ini", "nx2navi_xlate.exe", "nx2navi_xlate.id",
                                                "romfs-index.bin", "romfs-check.json"}:
        path = stage_seed / name
        assert digest(path) == sha
        shutil.copy2(path, stage / name)
        assert digest(stage / name) == sha
        files[name] = sha
assert "romfs-index.bin" in files
for name in ("romfs", "exefs"):
    target = baseline["asset_links"][name]
    link_env = dict(os.environ, PROBE_ASSET_TARGET=target, PROBE_ASSET_LINK=str(stage / name))
    subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
                    "$ErrorActionPreference='Stop'; New-Item -ItemType Junction -Path "
                    "$env:PROBE_ASSET_LINK -Target $env:PROBE_ASSET_TARGET | Out-Null"], env=link_env, check=True)
binary = stage / "ocarina.exe"
shutil.copy2(exe, binary)
assert digest(binary) == verified["sha256"]
profile = stage / "profile"
profile.mkdir()
player = INSTALL / "profile/save"
save_before = tracked_saves(player)
ini_before = digest(INSTALL / "nx2navi.ini")
settings = {"VK_VALIDATION": "1", "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "REPLAY_WORKERS": "3",
            "UBO_SNAPSHOT": "1", "TRACE": "perf", "FRAMEGEN": "off", "FULLSCREEN": "0",
            "SHADER_CACHE": str(stage / "shader-cache"), "INPUT": "none"}
if knob:
    settings[knob] = str(options.current_image_alias) if knob == "PROBE_CURRENT_IMAGE_ALIAS" else "1"
if options.bc_only:
    settings["BLOCK_VIEWS_3D"] = "0"
if options.shader_pointer_table:
    settings.update(PROBE_DEVICE_POINTER_TABLE="2", GPA_TWIN_MAX_KB="0", FEEDBACK="0", EVENT_ORDER="0")

if options.sample_only or options.pool_only or options.pool_finite or options.pooled_dispatch or options.required_fallbacks or options.pinned_b2t or options.ordered_t2t or options.storage_first_write or options.storage_dirty_write or options.storage_write_plan or options.device_pointer_table or options.graphics_device_pointer or options.current_image_alias:
    settings["FEEDBACK"] = "0"
if options.byte_index:
    settings.update(MEMORY="import", UBO_SNAPSHOT="0", FEEDBACK="0")
mesh_probe = options.meshfb or options.meshfb_negative or options.meshfb_storage_phases or options.meshfb_task_pointer
if options.meshfb:
    settings.update(PROBE_NATIVE_MESH_RMW="1", MESH_FALLBACK="0", GPA_TWIN_MAX_KB="0",
                    LOG_MESH="1", GRAPHICS_PREP_TRACE="1", WB_MERGE="1", WB_LAZY="0", EVENT_ORDER="0", FEEDBACK="0")
if disable_ngx or mesh_probe:
    settings["DLAA"] = "0"
env = {k: v for k, v in os.environ.items() if not k.startswith("NX2NAVI_")}
env.update({"NX2NAVI_" + k: v for k, v in settings.items()})
args = [str(binary), "--profile", str(profile), "--probe-meshfb" if mesh_probe else "--probe-vkexec"]
meta = dict(executable_sha256=verified["sha256"], checkpoint_sha256=archive["archive_sha256"],
            census_sha256=None if mode else digest(OUT / "probe-census.json"), version=verified["version"], private_stage=str(stage),
            settings=settings, arguments=args, private_companions=files, started=datetime.now(timezone.utc).isoformat())
log = OUT / (("probe-meshfb" if mesh_probe else "probe-vkexec") + suffix + ".log")
run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
lock = run_game.take_gpu_lock(stage)
try:
    active = competing()
    allowed = {"clang.exe", "clang++.exe"}
    meta["independent_compilers"] = [entry for entry in active if entry[1].lower() in allowed]
    others = [entry for entry in active if entry[1].lower() not in allowed]
    if others:
        raise RuntimeError(f"Another game or link is already running: {others}")
    assert digest(binary) == verified["sha256"] == digest(exe)
    with log.open("xb") as output:
        process = subprocess.Popen(args, cwd=stage, env=env, stdout=output, stderr=subprocess.STDOUT)
        try:
            meta["exit_code"] = process.wait(timeout=180)
        except subprocess.TimeoutExpired:
            process.terminate()
            process.wait(timeout=20)
            meta["exit_code"] = 124
    meta["other_processes_after"] = competing()
    meta["verified_executable_unchanged"] = digest(binary) == verified["sha256"] == digest(exe)
finally:
    run_game.release_gpu_lock(lock)
    meta["player_save_unchanged"] = tracked_saves(player) == save_before
    meta["player_ini_unchanged"] = digest(INSTALL / "nx2navi.ini") == ini_before
    meta["ended"] = datetime.now(timezone.utc).isoformat()
    if log.is_file():
        text = log.read_text(errors="replace")
        meta["log_sha256"] = digest(log)
        meta["validation_layer_unavailable"] = "VK_LAYER_KHRONOS_validation is not installed" in text
        meta["pinned_clear_exercised"] = "pinned clear and inherited render target preserved old native pixels through same-address replacement" in text
        meta["present_only_passed"] = "probe-vkexec: present-only passed" in text
        meta["bc_passed"] = "probe-vkexec: ordered BC pass passed" in text
        meta["sample_restore_passed"] = "probe-vkexec: ordered sample restore passed" in text and meta["exit_code"] == 0
        meta["pool_restore_passed"] = "ordered pool restore passed" in text and meta["exit_code"] == 0
        meta["meshfb_passed"] = "probe-meshfb: passed" in text and meta["exit_code"] == 0
        meta["meshfb_checked_teardown"] = "checked backend shutdown retired the mesh fallback owner" in text
        meta["meshfb_canceled_unsubmitted"] = "recorded and canceled one unsubmitted statistics copy" in text
        meta["native_checks_passed"] = (pass_line in text or (not mode and "probe-vkexec: scoped RT/pinned/fixed passed" in text)) and meta["exit_code"] == 0
        if options.meshfb:
            correct = re.findall(r"scalar\+bitmap scene (\d+) same mirror (\w+) incarnation ([1-9]\d*) base (0x[0-9a-f]+), four scalar and one bitmap receipts, 5120 exact original-result pixels and 6240 guarded bytes, final words 8/12/10/40=84/104/52/38", text, re.I)
            stopped = re.findall(r"scalar\+bitmap known-unhanded scene (\d+), four scalar and one bitmap receipts, 6240 bytes unchanged", text)
            scalar = re.findall(r"native mesh word complete output (\d+)/(\d+) address (0x[0-9a-f]+) generation (\d+) executed ([01]) visible ([01])", text, re.I)
            bitmap = re.findall(r"native (?:fragment|mesh|graphics) bitmap complete output (\d+)/(\d+) address (0x[0-9a-f]+) words (\d+) executed (\d+) extents (\d+) visible ([01])", text, re.I)
            receipts_ok = False
            if len(correct) == len(stopped) == 1:
                scene, _, _, base_address = correct[0]
                canceled_scene = stopped[0]
                base = int(base_address, 16)
                actual_scalar = [(int(ordinal), int(address, 16) - base, int(executed), int(visible))
                                 for seq, ordinal, address, _, executed, visible in scalar if seq == scene]
                actual_bitmap = [(int(ordinal), int(address, 16), words, executed, extents, visible)
                                 for seq, ordinal, address, words, executed, extents, visible in bitmap if seq == scene]
                receipts_ok = (len(actual_scalar) == 4 and len(actual_bitmap) == 1 and
                    [(off, took, visible) for _, off, took, visible in sorted(actual_scalar)] ==
                        [(32, 1, 1), (48, 1, 1), (40, 1, 1), (160, 0, 1)] and
                    len({ordinal for ordinal, *_ in actual_scalar}) == 4 and
                    all(ordinal < actual_bitmap[0][0] for ordinal, *_ in actual_scalar) and
                    actual_bitmap[0][1:] == (base, "1552", "3", "3", "1") and int(canceled_scene) > int(scene) and
                    not any(row[0] == canceled_scene for row in scalar + bitmap))
            meta["scalar_bitmap_witness"] = {"native": correct, "known_unsent": stopped, "scalar": scalar, "bitmap": bitmap}
            meta["native_checks_passed"] &= receipts_ok and meta["meshfb_passed"] and meta["meshfb_checked_teardown"]
        if options.meshfb_negative:
            meta["native_checks_passed"] = (meta["exit_code"] == 70 and pass_line in text and
                "the picture of the first 24 is whole, the draw was counted" not in text and "probe-meshfb: passed" not in text)
        if options.meshfb_storage_phases:
            meta["native_checks_passed"] &= (
                "both real task and mesh dispatches shared the prepared storage image, "
                "final-only cancellation preserved its image, and 6144 exact storage pixels matched" in text
                and meta["meshfb_checked_teardown"])
        if options.meshfb_task_pointer:
            meta["native_checks_passed"] &= (
                re.search(r"two actual task-written device pointers selected [1-9][0-9]* exact mesh pixels "
                          r"through two completed private phases", text) is not None
                and meta["meshfb_checked_teardown"])
        if options.pool_finite or options.pool_only:
            selection = "finite uniform-index" if options.pool_finite else "per-invocation"
            proof = (f"{selection} sampled pool kept the left VkImage and restored the updated right member "
                     "once (1024 exact pixels per draw)")
            meta["native_checks_passed"] &= proof in text
        if options.current_image_alias == 14:
            meta["native_checks_passed"] &= ("actual padded bound footprint 128x63, 8064 meaningful pixels in 8192 held bytes" in text and
                "8064 earlier and 8064 current native pixels verified after the real prefix" in text)
        elif options.current_image_alias in {12, 13}:
            canceled = options.current_image_alias == 13
            meta["native_checks_passed"] &= (f"current image alias mode {options.current_image_alias} existing 128x64 mixed LOAD" in text and
                f"{0 if canceled else 247} actual draw pixels and 8192 exact current pixels (canceled {int(canceled)})" in text and
                "8192 earlier and 8192 current native pixels verified after the real prefix" in text)
        elif options.current_image_alias == 10:
            meta["native_checks_passed"] &= ("current image alias mode 10 old physical bound image" in text and
                "8192 earlier and 8192 current native pixels verified after the real prefix" in text and
                "preserved 7680 earlier bytes, applied 512 later bytes, and matched 8192 native receiver pixels" in text)
        elif options.current_image_alias == 9:
            meta["native_checks_passed"] &= "retired the native placement; 2 actual writers and 8192 preserved current pixels" in text
        elif options.current_image_alias == 8:
            meta["native_checks_passed"] &= ("current image alias mode 8 seed from two native writers into 64x64 new LOAD, "
                "247 scissored native draw pixels, 4096 exact readback pixels" in text)
        elif options.current_image_alias == 23:
            meta["native_checks_passed"] &= ("regional T2T retained it" in text and
                "exact current alias direct sampled 4096 correctly swizzled native pixels" in text and
                "identity-view ClearTexture + regional T2T + direct prospective sample verified 4096 bytes (128 preserved padding)" in text)
        elif options.current_image_alias:
            alias_mode = options.current_image_alias
            meta["native_checks_passed"] &= (
                f"current image alias mode {alias_mode}," in text and
                "preserved 7680 earlier bytes, applied 512 later bytes, and matched 8192 native receiver pixels" in text)
            alias_paths = {2:"later box 5,3 16x8 in 32x16", 3:"exact current alias direct sampled 8192 correctly swizzled native pixels",
                           4:"exact current alias finite pool sampled 8192 correctly swizzled native pixels",
                           5:"exact current alias per-invocation pool sampled 8192 correctly swizzled native pixels",
                           6:"actual render clears:", 7:"actual render clears and 589 partial LOAD draw pixels:"}
            if alias_mode in alias_paths:
                meta["native_checks_passed"] &= alias_paths[alias_mode] in text
        if options.graphics_device_pointer:
            meta["native_checks_passed"] &= "actual fragment pointer table remap produced 1024 exact pixels per mapping" in text
        if options.shader_pointer_table:
            meta["native_checks_passed"] &= "two shader-written table words selected two issued SSBOs with exact outputs and intact guards" in text
        if options.device_pointer_table:
            meta["native_checks_passed"] &= (
                "actual CPU-invisible pointer table and new virtual mapping selected different output buffers" in text
                and "32 exact RGBA values through one native set publication" in text)
        if options.byte_index:
            meta["native_checks_passed"] &= "two retained host reads and binds, 1024 exact drawn and 1024 clear pixels" in text
        if options.ordered_t2t:
            meta["native_checks_passed"] &= (
                "one overlap scratch and three source restorations, including a directly seeded cold destination; checked 2048 pixels" in text)
        if options.storage_dirty_write:
            meta["native_checks_passed"] &= ("dirty storage selected one exact CPU refresh; distinct old/current native images" in text and
                "partial GPU ImageWrite then CPU WriteTexels; 5120 prior/current pixels verified" in text)
        if options.storage_first_write:
            meta["native_checks_passed"] &= (
                "installed one private image and checked 5120 prior/current pixels" in text or
                "installed 1 private images, used 0 sampled aliases and checked 5120 prior/current pixels" in text)
        if options.storage_write_plan:
            meta["native_checks_passed"] &= (
                "installed 2 private images, used 1 sampled aliases and checked 10240 prior/current pixels" in text)
    write(OUT / ("probe-run" + suffix + ".json"), meta)
print("probe exit", meta["exit_code"], "asserted mode passed", meta.get("native_checks_passed", False))
raise SystemExit(0 if meta.get("native_checks_passed") else (meta.get("exit_code") or 1))



