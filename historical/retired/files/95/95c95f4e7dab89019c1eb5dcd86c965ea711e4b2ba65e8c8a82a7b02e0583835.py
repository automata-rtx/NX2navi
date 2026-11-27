"""Build and run the isolated typed compute image fixture against its pinned parent."""

import argparse
from hashlib import file_digest, sha256
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
from types import SimpleNamespace
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
BACKGROUND = BUILD.parent / "tools/protected_harness"
sys.path.insert(0, str(BACKGROUND))
from isolated_desktop import launch
from protected_launch import MIB, CommitPressure, require_start_commit, wait_with_commit_guard

PARENT = BUILD / "resource-core-hybrid-direct-sampled-on-volume"
PARENT_SHA = "8d5af794bcc21546fa9420e57172f14c98c11f27e6423f227bce75e3f47e068a"
NATIVE = HERE / "native-on-8d5a"
UNITS = ("resource_core_registry.c", "vk_exec_draw.c", "vk_exec.c", "vk_exec_xfer.c", "vk_memory.c",
         "vk_texture.c", "vk_exec_probe.c")
BUILD_ALLOWANCE_MIB = 2304
COMPILE_UNIT_ALLOWANCE_MIB = 768
SYNTAX_ALLOWANCE_MIB = 512
# The same fixture on db8c reached 546 MiB at initialized Vulkan state.
PROBE_ALLOWANCE_MIB = 1024
# The renderer can keep 4,096 MiB of system commit outside optional texture metadata admission.
# Leave room for the fixture and other allocation debt before measuring ownership eligibility.
OWNERSHIP_START_MIB = 4096 + PROBE_ALLOWANCE_MIB + 128
# A passive sample around the isolated WSI smoke fell at most 108 MiB in three seconds.
LIVE_RESERVE_MIB = 1024
MONITOR_INTERVAL_SECONDS = 0.05


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def write(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8", newline="\n")


def held_read_joins(lines):
    rows = [dict(re.findall(r"(\w+)=([^\s]+)", line)) for line in lines]
    writes = [row for row in rows if row["role"] == "storage-write"]
    joins = []
    identity = ("image", "owner", "birth", "mapping", "format", "width", "height", "aspect", "mip", "layer")
    for read in (row for row in rows if row["role"] == "image-read"):
        for write in writes:
            if all(read[key] == write[key] for key in identity) and all(
                read["prior_" + key] == write[key] for key in ("scene", "ordinal", "part")
            ) and int(read["view"], 16) and int(write["view"], 16) and read["registration"] != write["registration"]:
                joins.append({"write": write, "read": read})
    return writes, joins


def add_fixture_observers(payload):
    memory_name = "runtime/vk_native_image_plane_memory.inc"
    memory = payload[memory_name].decode("utf-8")
    reserve = """    if (resource_core_budget_reserve(RC_BUDGET_TEXTURE, 0, &cost, &p->charge) != RC_ADMISSION_OK)
        return 0;
"""
    report = """    RcBudgetRefusal refusal = {0};
    if (resource_core_budget_reserve_report(RC_BUDGET_TEXTURE, 0, &cost, &p->charge, &refusal) != RC_ADMISSION_OK) {
        rt_log("fixture storage metadata refused: status=%d capacity=%#x unknown=%#x stale=%#x "
               "request=%llu ram_available=%llu commit_available=%llu image=%p",
               refusal.status, refusal.capacity_mask, refusal.unknown_mask, refusal.stale_mask,
               (unsigned long long)cost.amount[RC_BUDGET_COMMIT],
               (unsigned long long)refusal.available.amount[RC_BUDGET_RAM],
               (unsigned long long)refusal.available.amount[RC_BUDGET_COMMIT], (void *)image->image);
        return 0;
    }
"""
    assert memory.count(reserve) == 1
    payload[memory_name] = memory.replace(reserve, report).encode("utf-8")
    draw_name = "runtime/vk_compute_storage_draw.inc"
    draw = payload[draw_name].decode("utf-8")
    binding = "        const VkDescriptorImageInfo *descriptor = &slots[at].image;\n"
    binding_trace = """        rt_log("fixture storage binding: id=%u image=%p view=%p layout=%u scene=%llu ordinal=%llu",
            (unsigned)NVN_HANDLE_TEX(handle), (void *)image, (void *)descriptor->imageView,
            descriptor->imageLayout, (unsigned long long)read.scene, (unsigned long long)read.ordinal);
"""
    assert draw.count(binding) == 2
    payload[draw_name] = draw.replace(binding, binding + binding_trace, 1).encode("utf-8")
    name = "runtime/vk_compute_storage_texture.inc"
    source = payload[name].decode("utf-8")
    anchor = "    const tex_t *texture = &slot->t;\n"
    trace = """    rt_log("fixture storage selected reader: id=%d image=%p address=%#llx format=%u cut=%llu/%llu",
        id, (void *)image, (unsigned long long)(uintptr_t)texture->mem, format,
        (unsigned long long)read.scene, (unsigned long long)read.ordinal);
"""
    assert source.count(anchor) == 1
    payload[name] = source.replace(anchor, anchor + trace).encode("utf-8")


def isolated_compiler(command, *, cwd, env, check, stdout=None):
    stem = sha256(os.fsencode(subprocess.list2cmdline(command))).hexdigest()[:16]
    log = NATIVE / f"compiler-{stem}.log"
    allowance = BUILD_ALLOWANCE_MIB if stdout is not None else COMPILE_UNIT_ALLOWANCE_MIB
    if "-fsyntax-only" in command:
        allowance = SYNTAX_ALLOWANCE_MIB
    stats = {"startup_available_mib": require_start_commit(LIVE_RESERVE_MIB + allowance,
                                                           reserve_mib=LIVE_RESERVE_MIB),
             "own_allowance_mib": allowance, "live_reserve_mib": LIVE_RESERVE_MIB}
    child = None
    try:
        with log.open("wb") as errors:
            with launch(command, cwd=cwd, env=env, stdout=errors if stdout is None else stdout, stderr=errors,
                        commit_limit_bytes=allowance * MIB) as child:
                stats["exit_code"] = wait_with_commit_guard(child, 60 if stdout is None else 130, stats,
                    reserve_mib=LIVE_RESERVE_MIB, poll_seconds=MONITOR_INTERVAL_SECONDS)
    finally:
        if child is not None:
            stats["isolation"] = child.test_desktop
        write(log.with_suffix(".json"), stats)
    if check and stats["exit_code"]:
        raise RuntimeError(log.read_text(encoding="utf-8", errors="replace").strip())


def build(syntax_units=()):
    assert NATIVE.resolve() == NATIVE and not NATIVE.exists()
    allowance = SYNTAX_ALLOWANCE_MIB if syntax_units else BUILD_ALLOWANCE_MIB
    require_start_commit(LIVE_RESERVE_MIB + allowance, reserve_mib=LIVE_RESERVE_MIB)
    recipe = runpy.run_path(str(PARENT / "build_candidate.py"))
    proof = read(PARENT / "verified-build.json")
    checkpoint = read(PARENT / "checkpoint-verification.json")
    assert proof["sha256"] == checkpoint["exe_sha256"] == PARENT_SHA == digest(PARENT / "ocarina.exe")
    manifest_file = PARENT / "input-manifest.json"
    archive = PARENT / "source-overlay.zip"
    recipe["check_hash"](manifest_file, proof["input_manifest_sha256"])
    recipe["check_hash"](archive, proof["archive_sha256"])
    manifest = read(manifest_file)
    recipe["check_hash"](PARENT / "link.rsp", manifest["link_response_sha256"])
    with ZipFile(archive) as bundle:
        payload = {name: bundle.read(name) for name in manifest["source_overlay"]}
    assert {name: sha256(raw).hexdigest() for name, raw in payload.items()} == manifest["source_overlay"]

    lane = read(HERE / "lane.json")
    assert lane["parent_exe_sha256"] == PARENT_SHA and not lane["layout_changes"]
    for name, pin in lane["files"].items():
        path = HERE / "lane" / name
        assert path.resolve() == path and path.is_relative_to(HERE / "lane")
        recipe["check_hash"](path, pin["sha256"])
        payload[name] = path.read_bytes()

    source = recipe["SOURCE"]

    def original(name):
        relative = f"runtime/{name}"
        if relative in payload:
            return payload[relative].decode("utf-8").replace("\r\n", "\n")
        path = source / relative
        recipe["check_hash"](path, manifest["effective_source_inputs"][relative])
        return path.read_text(encoding="utf-8")

    NATIVE.mkdir()
    overlay = NATIVE / "fixture-overlay"
    runpy.run_path(str(HERE / "patch_probe.py"))["stage"](overlay, original)
    payload.update({f"runtime/{file.name}": file.read_bytes() for file in overlay.iterdir()})
    add_fixture_observers(payload)
    roots = []
    for name, raw in sorted(payload.items()):
        path = NATIVE / "inputs" / name
        recipe["materialize"](path, raw)
        roots.append({"type": "file", "name": (source / name).as_posix(), "external-contents": path.as_posix()})
    mapping = NATIVE / "overlay.json"
    write(mapping, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    ordered = recipe["read_response"](PARENT / "link.rsp")
    if not syntax_units:
        inherited = manifest["baseline_link_inputs"] | manifest["recompiled_objects"]
        recipe["check_hashes"]({str(path): inherited[str(path)] for path in ordered})
        recipe["check_hashes"](manifest["generated_or_external_inputs"])
    base = read(recipe["HYBRID"] / "input-manifest.json")
    recipe["stage_compile_templates"](base, list(UNITS), ordered)
    for name in UNITS:
        selected, = (path for path in ordered if path.name == f"rt_{Path(name).stem}.o")
        cmd = base["compile"][name]
        cmd[cmd.index("-o") + 1] = str(selected)

    environment = recipe["link_environment"](base)
    recipe["compile_units"].__globals__.update(OUT=NATIVE, subprocess=SimpleNamespace(run=isolated_compiler))
    if syntax_units:
        commands = {}
        for name in syntax_units:
            selected, _ = recipe["compile_units"](base, [name], mapping, ordered, environment, syntax_only=True)
            commands.update(selected)
        write(NATIVE / "verified-syntax.json", {"parent_exe_sha256": PARENT_SHA, "commands": commands,
                                                 "source_overlay": {name: sha256(raw).hexdigest() for name, raw in payload.items()}})
        return
    commands, replacements = recipe["compile_units"](base, list(UNITS), mapping, ordered, environment)
    link = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    exe, _, _, response, libraries = recipe["link_candidate"]({**manifest, "link": link}, ordered, replacements, environment)
    assert libraries == manifest["additional_link_inputs"]
    final = NATIVE / "ocarina.exe"
    exe.replace(final)
    write(NATIVE / "verified-probe.json", {
        "parent_exe_sha256": PARENT_SHA,
        "parent_archive_sha256": proof["archive_sha256"],
        "source_overlay": {name: sha256(raw).hexdigest() for name, raw in sorted(payload.items())},
        "compile": commands,
        "exe_sha256": digest(final),
        "response_sha256": digest(response),
    })


def run(modes):
    exe = NATIVE / "ocarina.exe"
    proof = read(NATIVE / "verified-probe.json")
    assert exe.resolve() == exe and digest(exe) == proof["exe_sha256"] and proof["parent_exe_sha256"] == PARENT_SHA
    stage = read(PARENT / "gameplay/resource-path-game-stage.json")
    for name, expected in stage["file_sha256"].items():
        if not re.fullmatch(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll", name):
            continue
        source = Path(stage["stage"]) / name
        assert digest(source) == expected
        shutil.copyfile(source, NATIVE / name)
        assert digest(NATIVE / name) == expected

    project = BUILD.parent.parents[1]
    sys.path.insert(0, str(project / "tools"))
    import run_game

    settings = {
        "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "MEMORY": "import", "FEEDBACK": "0", "DLAA": "0",
        "ASTC": "gpu", "FRAMEGEN": "off", "FSR4": "0", "VK_VALIDATION": "1", "FULLSCREEN": "0",
        "VK_RECORDER": "0", "SUBMIT_BATCH": "1", "WB_SPLIT": "0", "PIPE_PREBUILD": "0", "PIPE_SYNC": "1",
        "PIPE_BINARIES": "0", "PIPELINE_CACHE": str(NATIVE / "pipeline-cache.bin"),
        "SHADER_CACHE": str(NATIVE / "shader-cache"), "COMPUTE_STORAGE_TRACE": "1",
    }
    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}
    env.update({f"NX2NAVI_{name}": value for name, value in settings.items()})
    run_game.GPU_LOCK = project / "build/.gpu-run.lock"
    lock = run_game.take_gpu_lock(NATIVE)
    try:
        for mode in modes:
            startup = require_start_commit(OWNERSHIP_START_MIB, reserve_mib=LIVE_RESERVE_MIB)
            case = NATIVE / f"case-{mode}"
            case.mkdir()
            profile = case / "profile"
            profile.mkdir()
            log = case / "probe.log"
            stats = {"startup_available_mib": startup, "own_allowance_mib": PROBE_ALLOWANCE_MIB,
                     "ownership_start_mib": OWNERSHIP_START_MIB, "live_reserve_mib": LIVE_RESERVE_MIB,
                     "monitor_interval_seconds": MONITOR_INTERVAL_SECONDS}
            child = None
            try:
                with log.open("wb") as output:
                    with launch([str(exe), "--profile", str(profile), "--probe-vkexec"], cwd=NATIVE, stdout=output,
                                env=dict(env, NX2NAVI_PROBE_DIRECT_STORAGE=str(mode)),
                                commit_limit_bytes=PROBE_ALLOWANCE_MIB * MIB) as child:
                        exit_code = wait_with_commit_guard(child, 70, stats, reserve_mib=LIVE_RESERVE_MIB,
                                                          poll_seconds=MONITOR_INTERVAL_SECONDS)
            except (CommitPressure, OSError, RuntimeError, subprocess.TimeoutExpired) as error:
                stats["error"] = str(error)
                raise
            finally:
                if child is not None:
                    stats["isolation"] = child.test_desktop
                write(case / "process.json", stats)
            raw = log.read_text(encoding="utf-8", errors="replace")
            issued = [line for line in raw.splitlines() if "compute-storage issued " in line]
            oracle = [line for line in raw.splitlines() if "focused-compute-storage: pass" in line]
            refusals = [line for line in raw.splitlines() if "fixture storage metadata refused:" in line]
            canceled = [dict(re.findall(r"(\w+)=([^\s]+)", line)) for line in raw.splitlines()
                        if "compute-storage restored known-unhanded" in line]
            prepaid = []
            pressure = []
            for index, line in enumerate(raw.splitlines(), 1):
                if marker := re.search(r"compute-storage prepaid (admitted|bound|released) ", line):
                    prepaid.append({"line": index, "state": marker[1], **dict(re.findall(r"(\w+)=([^\s]+)", line))})
                if "focused-compute-storage: optional pressure" in line:
                    pressure.append({"line": index, **dict(re.findall(r"(\w+)=([^\s]+)", line))})
            selections = [dict(re.findall(r"(\w+)=([^\s]+)", line)) for line in raw.splitlines()
                          if "fixture storage binding:" in line]
            remap = re.search(r"focused-compute-storage: replacement address=(0x\w+) previous=(\w+) selected=(\w+)", raw)
            writes, joins = held_read_joins(issued)
            identity_passed = any(item["read"]["prior_completed"] == "1" for item in joins)
            if mode == 3:
                identity_passed &= (len(writes) == 2 and len(joins) == 1 and joins[0]["write"] == writes[0] and
                                    len(canceled) == 1 and canceled[0]["part"] == writes[1]["part"] and
                                    canceled[0]["image"] == writes[0]["image"] and
                                    canceled[0]["prior_part"] == writes[0]["part"])
            elif mode == 4:
                readers = [row for row in selections if row["id"] == "18"]
                identity_passed = (not joins and bool(remap) and remap[2] != remap[3] and bool(readers) and
                                   readers[-1]["image"] == remap[3] and int(readers[-1]["view"],16) != 0 and
                                   any(row["image"] == remap[2] and row["state"] == "released" for row in prepaid))
            elif mode == 5:
                identity_passed = any(item["write"]["part"] == item["read"]["part"] and
                                      item["read"]["prior_completed"] == "0" for item in joins)
            elif mode == 6:
                before, after = (pressure if len(pressure) == 2 else ({}, {}))
                pressure_held = (before.get("phase") == "before" and after.get("phase") == "after" and all(
                    row["status"] == "1" and int(row["capacity"], 16) & 2 and row["available"] == "0"
                    for row in pressure))
                identity_passed &= (pressure_held and len(writes) == 2 and len(joins) == 1 and
                                    writes[0]["image"] != writes[1]["image"] and joins[0]["write"] == writes[1])
                if identity_passed:
                    writer = writes[1]
                    events = {row["state"]: row["line"] for row in prepaid if
                              row["image"] == writer["image"] and row["birth"] == writer["birth"]}
                    identity_passed = ("admitted" in events and "bound" in events and
                                       events["admitted"] < before["line"] < events["bound"] < after["line"])
            isolation = stats["isolation"]
            isolated = (isolation["input_before"] == isolation["input_after"] and
                        not isolation["isolated_desktop_became_input"] and isolation["desktop_handle_closed"] and
                        isolation["job_handle_closed"] and isolation["job_processes_after_cleanup"] == 0)
            passed = exit_code == 0 and len(oracle) == 1 and bool(writes) and identity_passed and isolated
            write(case / "run.json", {"mode": mode, "executable": proof["exe_sha256"], "parent": PARENT_SHA,
                                      "passed": passed, "exit_code": exit_code, "log_sha256": digest(log),
                                      "process_sha256": digest(case / "process.json"),
                                      "numeric_oracle": oracle, "issued": issued, "producer_reader_joins": joins,
                                      "optional_metadata_refusals": refusals, "known_unhanded_restorations": canceled,
                                      "prepaid_metadata_events": prepaid, "optional_commit_pressure": pressure,
                                      "selected_reader_descriptors": selections,
                                      "same_address_replacement": remap.groups() if remap else None,
                                      "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in raw})
            print(f"Mode {mode}: {'passed' if passed else 'failed'}", flush=True)
            if not passed:
                raise RuntimeError(f"Typed compute fixture failed. See {log}")
    finally:
        run_game.release_gpu_lock(lock)
    assert digest(exe) == proof["exe_sha256"]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("build", "run", "syntax"))
    parser.add_argument("cases", nargs="*")
    args = parser.parse_args()
    if args.mode == "build":
        if args.cases:
            parser.error("build does not take case numbers")
        build()
    elif args.mode == "syntax":
        if not args.cases or any(name not in UNITS for name in args.cases):
            parser.error("syntax needs names of the native fixture translation units")
        NATIVE = HERE / f"syntax-on-8d5a-{Path(args.cases[0]).stem}"
        build(tuple(args.cases))
    else:
        if any(case not in {"1", "2", "3", "4", "5", "6"} for case in args.cases):
            parser.error("case numbers must be 1 through 6")
        run(tuple(map(int, args.cases)) or (2, 1, 3, 4, 5, 6))
