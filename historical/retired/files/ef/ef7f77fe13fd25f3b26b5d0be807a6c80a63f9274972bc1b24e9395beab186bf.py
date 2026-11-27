"""Relink and run the offscreen, synthetic array texture fixture."""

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
    original = replace_once(original, "    uint64_t first = 0, last = 0;", """    if (getenv("NX2NAVI_PROBE_CPU_MIPS")) {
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
    overrides["runtime/focused_mip_probe.inc"] = (FOCUS / "probe.inc").read_bytes()
    overrides["runtime/focused_mip_evict.inc"] = (FOCUS / "eviction.inc").read_bytes()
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
    # All three units use the verified UCRT64 C command and the exact existing include search order.
    template = build.read_json(build.HYBRID / "input-manifest.json")["compile"]["vk_texture.c"]
    env = build.link_environment(manifest)
    for unit in ("vk_exec_probe", "vk_exec_draw", "vk_texture"):
        name = f"rt_{unit}.o"
        owners = [path for path in ordered if path.name == name]
        build.require(len(owners) == 1, f"Unable to identify original object for {unit}")
        command = template.copy()
        command[command.index("-ivfsoverlay") + 1] = str(overlay)
        command[command.index("-o") + 1] = str(objects / name)
        command[-1] = str(source / "runtime" / f"{unit}.c")
        command[1:1] = [f"-DFOCUSED_ARRAY_RECEIPTS={int(b'view_layers' in overrides['runtime/vk_cpu_sample.h'])}"]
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


def run_probe(out, control):
    proof = build.read_json(out / "verified-probe.json")
    exe = out / "ocarina.exe"
    build.check_hash(exe, proof["exe_sha256"])
    profile = out / "profile"
    profile.mkdir(exist_ok=True)
    stage_def = build.read_json(STAGE / "gameplay/resource-path-game-stage.json")
    stage_seed = Path(stage_def["stage"])
    for name, digest in stage_def["file_sha256"].items():
        if not re.fullmatch(r"sdl3\.dll|lib(?:gcc_s_seh-1|iconv-2|opus-0|stdc\+\+-6|vpx-1|winpthread-1|zstd)\.dll", name):
            continue
        source = stage_seed / name
        build.check_hash(source, digest)
        shutil.copy2(source, out / name)
        build.check_hash(out / name, digest)
    settings = {"PROBE_CPU_MIPS": "1", "REPLAY_ASYNC": "0", "REPLAY_PIPE": "0", "MEMORY": "import",
                "FEEDBACK": "0", "DLAA": "0", "FRAMEGEN": "off", "FSR4": "0", "VK_VALIDATION": "1",
                "FULLSCREEN": "0", "PIPE_PREBUILD": "0", "PIPE_SYNC": "1", "SHADER_CACHE": str(out / "shader-cache")}
    if control:
        settings["PROBE_CPU_MIP_CONTROL"] = "1"
    env = {name: value for name, value in os.environ.items() if not name.startswith("NX2NAVI_")}
    env.update({f"NX2NAVI_{name}": value for name, value in settings.items()})
    args = [str(exe), "--profile", str(profile), "--probe-vkexec"]
    sys.path.insert(0, str(PROJECT / "tools"))
    import run_game
    run_game.GPU_LOCK = PROJECT / "build/.gpu-run.lock"
    lock = run_game.take_gpu_lock(out)
    log = out / "probe.log"
    for number in range(1, 100):
        if not log.exists():
            break
        earlier = out / f"probe-attempt-{number}.log"
        if not earlier.exists():
            log.replace(earlier)
            receipt = out / "run.json"
            if receipt.is_file():
                receipt.replace(out / f"probe-attempt-{number}.json")
            break
    try:
        with log.open("w", encoding="utf-8") as stream:
            result = subprocess.run(args, cwd=out, env=env, stdout=stream, stderr=subprocess.STDOUT, timeout=70)
    finally:
        run_game.release_gpu_lock(lock)
    data = log.read_text(encoding="utf-8", errors="replace")
    lines = [line for line in data.splitlines() if line.startswith(("focused-cpu-mip:", "probe-vkexec: FAILED"))]
    build.check_hash(exe, proof["exe_sha256"])
    passed = result.returncode == 0 and any("passed pixels=" in line for line in lines)
    build.write_json(out / "run.json", {"executable": proof["exe_sha256"], "parent": proof["parent_exe_sha256"],
        "args": args, "settings": settings, "exit_code": result.returncode, "log_sha256": build.file_hash(log),
        "passed": passed, "receipts": lines,
        "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in data})
    print(*lines, sep="\n", flush=True)
    build.require(passed, f"Native fixture failed (exit {result.returncode}); see {log}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--parent-control", action="store_true", help="test sample and guard behavior on stage 02")
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--run-only", action="store_true")
    parser.add_argument("--attempt", help="write to a new named probe leaf")
    options = parser.parse_args()
    parent = build.PREVIOUS if options.parent_control else STAGE
    label = options.attempt or ("parent-control" if options.parent_control else "candidate")
    build.require(re.fullmatch(r"[a-z0-9][a-z0-9-]*", label), "Invalid probe attempt name")
    out = FOCUS / label
    out.mkdir(exist_ok=True)
    if not options.run_only:
        make_probe(parent, out)
    if not options.build_only:
        run_probe(out, options.parent_control)


if __name__ == "__main__":
    main()
