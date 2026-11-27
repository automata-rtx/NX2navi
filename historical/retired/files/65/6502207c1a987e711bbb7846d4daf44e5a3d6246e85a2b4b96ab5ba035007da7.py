"""Relink and run the offscreen, synthetic converted ASTC fixture."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from pathlib import Path
from zipfile import ZipFile
import importlib.util
import os
import re
import runpy
import shutil
import subprocess
import sys


FOCUS = Path(__file__).resolve().parent
STAGE = FOCUS.parent
REPO = STAGE.parents[1]
PROJECT = REPO.parents[1]


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


build = module("build_candidate", STAGE / "build_candidate.py")
shaders = module("make_mip_probe", FOCUS / "make_mip_probe.py")


def replace_once(text, original, new):
    build.require(text.count(original) == 1, f"Fixture hook changed: {original[:70]}")
    return text.replace(original, new, 1)


def make_probe(parent, out):
    proof = build.read_json(parent / "verified-build.json")
    build.check_hash(parent / "ocarina.exe", proof["sha256"])
    build.check_hash(parent / "input-manifest.json", proof["input_manifest_sha256"])
    build.check_hash(parent / "source-overlay.zip", proof["archive_sha256"])
    manifest = build.read_json(parent / "input-manifest.json")
    build.check_hash(parent / "link.rsp", manifest["link_response_sha256"])
    inherited_objects = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
    ordered = build.read_response(parent / "link.rsp")
    selected = {str(path): inherited_objects[str(path)] for path in ordered}
    build.check_hashes(selected)
    build.check_hashes(manifest["generated_or_external_inputs"])
    build.check_hashes(manifest["additional_link_inputs"])

    source = build.SOURCE
    with ZipFile(parent / "source-overlay.zip") as bundle:
        overrides = {name: bundle.read(name) for name in manifest["source_overlay"]}
    for name, data in overrides.items():
        build.require(sha256(data).hexdigest() == manifest["effective_source_inputs"][name], name)

    fixture = source / "runtime/vk_exec_probe.c"
    build.check_hash(fixture, manifest["effective_source_inputs"]["runtime/vk_exec_probe.c"])
    original = fixture.read_text(encoding="utf-8")
    original = replace_once(original, "\nint probe_vkexec(void) {", '\n#include "focused_mip_probe.inc"\n\nint probe_vkexec(void) {')
    original = replace_once(original, "    uint64_t first = 0, last = 0;", """    if (getenv("NX2NAVI_PROBE_ASTC_MATERIAL")) {
        int bad = focused_cpu_sample_probe(b, guest);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
    uint64_t first = 0, last = 0;""")
    overrides["runtime/vk_exec_probe.c"] = original.encode()
    execution_name = "runtime/vk_exec.c"
    if execution_name in overrides:
        execution = overrides[execution_name].decode()
    else:
        execution_source = source / execution_name
        build.check_hash(execution_source, manifest["effective_source_inputs"][execution_name])
        execution = execution_source.read_text(encoding="utf-8")
    execute = replace_once(execution,
        "    return ex->recorded - part_start;   // what the last part holds",
        "    extern int focused_conversion_finish_recording(int recorded);\n"
        "    return focused_conversion_finish_recording(ex->recorded - part_start);")
    if "vk_exec_cpu_sample_retry_end" in execute:
        execute = replace_once(execute, "                    op_again(ex, h);",
            "                    extern void focused_conversion_before_replay(unsigned);\n"
            "                    focused_conversion_before_replay(h->op);\n"
            "                    op_again(ex, h);")
        execute = replace_once(execute,
            "        if (vk_texture_deferred_take()) {   // a lookup would have made or taken back a texture entry: in turn, again",
            "        if (vk_texture_deferred_take()) {\n"
            "            extern void focused_conversion_before_replay(unsigned);\n"
            "            focused_conversion_before_replay(o->op);")
    overrides["runtime/vk_exec.c"] = execute.encode()

    if "runtime/vk_converted_retry.inc" in overrides:
        name = "runtime/vk_exec_draw.c"
        draw = replace_once(overrides[name].decode(), "                        cx->bind_images[nd + k] = ti;",
            "                        cx->bind_images[nd + k] = ti;\n"
            "                        extern int focused_conversion_later_defer(int, VkImage, const VkCpuSampleRead *);\n"
            "                        extern void focused_force_texture_deferred(void);\n"
            "                        const VkCpuSampleRead *recent = cx->cpu_sample_count ?\n"
            "                            &cx->cpu_samples[cx->cpu_sample_count - 1].read : NULL;\n"
            "                        if (focused_conversion_later_defer(NVN_HANDLE_TEX(h), ti, recent))\n"
            "                            focused_force_texture_deferred();")
        overrides[name] = draw.encode()
        overrides["runtime/vk_texture.c"] += b"\nvoid focused_force_texture_deferred(void) { tex_deferred = 1; }\n"


    overrides["runtime/vk_texture.c"] += b'\n#include "focused_mip_evict.inc"\n'
    lifetime = overrides["runtime/vk_cpu_sample_draw.inc"].decode()
    lifetime = replace_once(lifetime, "static void cpu_sample_before_draw(const VkExec *ex) {",
        "extern void focused_cpu_sample_before_issue(const VkCpuSampleRead *);\n\n"
        "static void cpu_sample_before_draw(const VkExec *ex) {")
    lifetime = replace_once(lifetime, "    int recordable = 1;\n", """    for (uint32_t i = 0; i < draw->cpu_sample_count; ++i)
        focused_cpu_sample_before_issue(&draw->cpu_samples[i].read);
    int recordable = 1;
""")
    overrides["runtime/vk_cpu_sample_draw.inc"] = lifetime.encode()
    converted_retry = "runtime/vk_converted_retry.inc"
    if converted_retry in overrides:
        recovery = replace_once(overrides[converted_retry].decode(),
            "    unlock();\n    // Collect handed work only",
            "    unlock();\n"
            "    extern void focused_conversion_retry_unlocked(const VkCpuSampleRead *);\n"
            "    focused_conversion_retry_unlocked(read);\n"
            "    // Collect handed work only")
        overrides[converted_retry] = recovery.encode()

    overrides["runtime/focused_mip_probe.inc"] = (FOCUS / "probe.inc").read_bytes()
    overrides["runtime/focused_mip_evict.inc"] = (FOCUS / "eviction.inc").read_bytes()
    overrides["runtime/focused_material_observation.h"] = (FOCUS / "material_observation.h").read_bytes()
    marker = runpy.run_path(str(REPO / "tools/check_content.py"))["GENERATED_MARKER"]
    assembler = REPO / "tools/make_dlaa_mask.py"
    assembler_hash = build.file_hash(assembler)
    generated = out / "focused_mip_probe_spv.h"
    shaders.generate(generated, assembler, marker)
    overrides["runtime/focused_mip_probe_spv.h"] = generated.read_bytes()

    roots = []
    for name, contents in sorted(overrides.items()):
        target = out / "inputs" / name
        build.materialize(target, contents)
        roots.append({"type": "file", "name": (source / name).as_posix(), "external-contents": target.as_posix()})
    overlay = out / "overlay.json"
    build.write_json(overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})

    objects = out / "objects"
    objects.mkdir(exist_ok=True)
    commands, replacements = {}, {}
    # The units use the verified UCRT64 C command and the exact existing include search order.
    template = build.read_json(build.HYBRID / "input-manifest.json")["compile"]["vk_texture.c"]
    env = build.link_environment(manifest)
    for unit in ("vk_exec_probe", "vk_exec_draw", "vk_exec", "vk_texture"):
        name = f"rt_{unit}.o"
        owners = [path for path in ordered if path.name == name]
        build.require(len(owners) == 1, f"Unable to identify original object for {unit}")
        command = template.copy()
        command[1:1] = [f"-DFOCUSED_CONVERTED={int(b'astc_policy' in overrides['runtime/vk_cpu_sample.h'])}"]
        command[command.index("-ivfsoverlay") + 1] = str(overlay)
        command[command.index("-o") + 1] = str(objects / name)
        command[-1] = str(source / "runtime" / f"{unit}.c")
        commands[name] = command
        replacements[owners[0]] = objects / name

    def compile_unit(command):
        subprocess.run(command, cwd=out, env=env, check=True)

    with ThreadPoolExecutor(max_workers=2) as pool:
        list(pool.map(compile_unit, commands.values()))
    build.OUT = out
    link_flags = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    exe, link, link_map, response, libraries = build.link_candidate({**manifest, "link": link_flags}, ordered, replacements, env)
    build.require(libraries == manifest["additional_link_inputs"], "Fixture link changed inherited runtime libraries")
    final = out / "ocarina.exe"
    exe.replace(final)
    build.check_hashes(selected)
    build.check_hash(parent / "ocarina.exe", proof["sha256"])
    build.check_hash(assembler, assembler_hash)
    artifact = {"exe_sha256": build.file_hash(final), "parent_exe_sha256": proof["sha256"],
                "parent_archive_sha256": proof["archive_sha256"], "compile": commands, "link": link,
                "assembler_sha256": assembler_hash,
                "source_overlay": {name: sha256(value).hexdigest() for name, value in overrides.items()},
                "reused_objects": selected, "rebuilt_objects": {str(p): build.file_hash(p) for p in replacements.values()},
                "response_sha256": build.file_hash(response), "link_map_sha256": build.file_hash(link_map)}
    build.write_json(out / "verified-probe.json", artifact)
    print(f"Built native fixture {artifact['exe_sha256']} from {proof['sha256']}", flush=True)


def fault_receipts(lines):
    def fields(line):
        return dict(word.split("=", 1) for word in line.split() if "=" in word)

    observed = {(f["scene"], f["ordinal"]): f for line in lines if line.startswith("focused-astc-material: encoding=")
                for f in [fields(line)]}
    retried = [fields(line) for line in lines if "cpu-sample conversion-retry" in line]
    aborted = [fields(line) for line in lines if "cpu-sample conversion-canceled" in line]
    external = [fields(line) for line in lines if line.startswith("focused-astc-material: externally-canceled")]
    build.require(not aborted and len(external) == 1 and external[0]["report-untouched"] == "1" and
                  any("prior-target-after-external-cancel" in line for line in lines),
                  "Temporary pressure must complete, and a distinct external discard must leave old pixels")
    linked = []
    for retry in retried:
        issue = observed.get((retry["scene"], retry["ordinal"]))
        build.require(issue and all(issue[key] == retry[key] for key in ("version", "payload")),
                      f"Retry lost its original source version before issue, scene {retry['scene']}")
        linked.append({"scene": retry["scene"], "ordinal": retry["ordinal"], "preparation": retry["preparation"],
                       "encoding": issue["encoding"], "version": retry["version"], "payload": retry["payload"]})
    dispositions = [(value["preparation"], value["encoding"]) for value in linked]
    build.require(dispositions.count(("upload", "unorm")) >= 2 and
                  {("restore", "unorm"), ("upload", "srgb"), ("restore", "srgb")} <= set(dispositions),
                  "Need two identified refusals on the first upload and matching recovery on each selected path")
    first = {(value["scene"], value["ordinal"], value["version"], value["payload"]) for value in linked
             if value["preparation"] == "upload" and value["encoding"] == "unorm"}
    build.require(len(first) == 1, "Successive first-upload refusals were different original operations")
    mutations = [fields(line) for line in lines if line.startswith("focused-astc-material: retry-raw-mutation")]
    build.require(len(mutations) == 1 and
                  tuple(mutations[0][key] for key in ("scene", "ordinal", "version", "payload")) in first,
                  "Raw storage mutation did not occur during the original two-refusal operation")
    replay_mutations = [fields(line) for line in lines if line.startswith("focused-astc-material: replay-raw-mutation")]
    replay_progress = [fields(line) for line in lines if line.startswith("focused-astc-material: replay-progress")]
    build.require(len(replay_mutations) == len(replay_progress) == 1, "Need one actual later-binding replay")
    original, = replay_mutations
    progress, = replay_progress
    received = observed.get((original["scene"], original["ordinal"]))
    successors = [row for row in observed.values() if row["version"] == progress["successor"]]
    build.require(received and all(received[key] == original[key] for key in ("version", "payload")) and
                  received["version"] == progress["original"] and received["format"] == "131" and
                  len(successors) == 1 and successors[0]["format"] == "137" and
                  int(successors[0]["scene"]) > int(received["scene"]) and
                  successors[0]["payload"] != received["payload"] and progress["later_red"] == "16",
                  "Later compatibility deferral did not issue the exact earlier version, canary, and successor")
    # The driver probe asserts the issue's replay flag before emitting replay-progress.
    # The production issue logger may have spent its once-per-frame CLASS/PATH budget earlier in this fixture.
    return {"same_original_version_retries": linked, "external_queue_disposition": external[0],
            "original_bytes_survived_unlocked_raw_mutation": mutations[0],
            "original_version_survived_later_binding_deferral": received,
            "later_version_and_binding": progress}


def run_probe(out, control, fault_tests, external_cancel, no_progress):
    proof = build.read_json(out / "verified-probe.json")
    exe = out / "ocarina.exe"
    build.check_hash(exe, proof["exe_sha256"])
    profile = out / "profile"
    profile.mkdir(exist_ok=True)
    stage_def = build.read_json(STAGE.parent / "resource-core-hybrid-03/gameplay/resource-path-game-stage.json")
    stage_seed = Path(stage_def["stage"])
    for name, digest in stage_def["file_sha256"].items():
        if not re.fullmatch(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll", name):
            continue
        source = stage_seed / name
        build.check_hash(source, digest)
        shutil.copy2(source, out / name)
        build.check_hash(out / name, digest)
    settings = {"PROBE_ASTC_MATERIAL": "1", "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "MEMORY": "import",
                "FEEDBACK": "0", "DLAA": "0", "ASTC": "gpu", "ASTC_BC": "1", "ASTC_BC1": "1", "FRAMEGEN": "off", "FSR4": "0", "VK_VALIDATION": "1",
                "FULLSCREEN": "0", "VK_RECORDER": "0", "SUBMIT_BATCH": "1",
                "WB_SPLIT": "0", "PIPE_PREBUILD": "0", "PIPE_SYNC": "1", "SHADER_CACHE": str(out / "shader-cache")}
    if control:
        settings["PROBE_ASTC_MATERIAL_CONTROL"] = "1"
    if fault_tests:
        settings["PROBE_ASTC_MATERIAL_FAULTS"] = "1"
        settings["REPLAY_WORKERS"] = "1"
    if external_cancel:
        settings["PROBE_ASTC_EXTERNAL_CANCEL"] = "1"
    if no_progress:
        settings["PROBE_ASTC_NO_PROGRESS"] = "1"
    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}
    env.update({f"NX2NAVI_{name}": value for name, value in settings.items()})
    args = [str(exe), "--profile", str(profile), "--probe-vkexec"]
    sys.path.insert(0, str(PROJECT / "tools"))
    import run_game
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    lock = run_game.take_gpu_lock(out)
    log = out / ("probe-no-progress.log" if no_progress else "probe.log")
    receipt_file = out / ("run-no-progress.json" if no_progress else "run.json")
    for number in range(1, 100):
        if not log.exists():
            break
        earlier = out / f"{log.stem}-attempt-{number}.log"
        if not earlier.exists():
            log.replace(earlier)
            if receipt_file.is_file():
                receipt_file.replace(earlier.with_suffix(".json"))
            break
    try:
        with log.open("w", encoding="utf-8") as stream:
            result = subprocess.run(args, cwd=out, env=env, stdout=stream, stderr=subprocess.STDOUT, timeout=70)
    finally:
        run_game.release_gpu_lock(lock)
    data = log.read_text(encoding="utf-8", errors="replace")
    lines = [line for line in data.splitlines() if line.startswith(("focused-astc-material:", "probe-vkexec: FAILED"))
             or "class=converted-astc" in line or "cpu-sample conversion-" in line]
    build.check_hash(exe, proof["exe_sha256"])
    fault_evidence = {}
    if no_progress:
        refusal = [line for line in lines if "conversion-no-progress" in line or "conversion-failed" in line]
        issued = [line for line in lines if "class=converted-astc" in line or line.startswith("focused-astc-material: encoding=")]
        fatal = [line for line in data.splitlines() if "FATAL:" in line and "required converted texture preparation" in line
                 and "no compatible earlier capacity" in line]
        scratch = len(re.findall(r"ASTC scratch buffer of \d+ bytes failed", data))
        passed = result.returncode != 0 and not issued and bool(fatal) and bool(refusal) and scratch == 3
        fault_evidence = {"termination": fatal, "refusal": refusal, "issued": issued, "native_scratch_refusals": scratch}
    else:
        passed = result.returncode == 0 and any("passed pixels=" in line for line in lines)
    if passed and fault_tests:
        fault_evidence = fault_receipts(lines)
    if passed and fault_tests:
        refusals = len(re.findall(r"ASTC scratch buffer of \d+ bytes failed", data))
        build.require(refusals >= 5, "The injected native scratch refusals did not reach the ASTC backend")
        fault_evidence["native_scratch_refusals"] = refusals
    build.write_json(receipt_file, {"executable": proof["exe_sha256"], "parent": proof["parent_exe_sha256"],
        "args": args, "settings": settings, "exit_code": result.returncode, "log_sha256": build.file_hash(log),
        "passed": passed, "receipts": lines, "fault_evidence": fault_evidence,
        "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in data})
    print(*lines, sep="\n", flush=True)
    build.require(passed, f"Native fixture failed (exit {result.returncode}); see {log}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--parent-control", action="store_true", help="test conversion pixels and guards on the pinned placement parent")
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--run-only", action="store_true")
    parser.add_argument("--attempt", help="write to a new named probe leaf")
    faults = parser.add_mutually_exclusive_group()
    faults.add_argument("--fault-tests", action="store_true")
    faults.add_argument("--external-cancel", action="store_true")
    faults.add_argument("--no-progress", action="store_true")
    options = parser.parse_args()
    parent = build.PREVIOUS if options.parent_control else STAGE
    label = options.attempt or ("parent-control" if options.parent_control else "candidate")
    build.require(re.fullmatch(r"[a-z0-9][a-z0-9-]*", label), "Invalid probe attempt name")
    out = FOCUS / label
    out.mkdir(exist_ok=True)
    build.require(not options.parent_control or not (options.fault_tests or options.external_cancel or options.no_progress),
                  "The parent fixture only covers the working conversion controls")
    if not options.run_only:
        make_probe(parent, out)
    if not options.build_only:
        run_probe(out, options.parent_control, options.fault_tests, options.external_cancel, options.no_progress)


if __name__ == "__main__":
    main()
