
"""Build a private Vulkan MapVirtual placement derivative from Stage 06."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import importlib.util
from pathlib import Path
import runpy
import subprocess
from zipfile import ZipFile


FOCUS = Path(__file__).resolve().parent
STAGE = FOCUS.parent
BUILD = STAGE.parent
REPO = BUILD.parent
PROJECT = REPO.parents[1]


def module(name, path):
    recipe = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(recipe)
    recipe.loader.exec_module(result)
    return result


reference = BUILD / "resource-core-hybrid-06"
recipe = STAGE / "build_candidate.py"
build = module("custody_build", recipe if recipe.is_file() else reference / "build_candidate.py")
shaders = module("custody_shaders", FOCUS / "make_compute_reader.py")
strict = module("strict_seed", BUILD / "resource-core-hybrid-gpu/focused-native/stage.py")


def hook(source, anchor, text):
    build.require(source.count(anchor) == 1, f"Unexpected fixture hook inventory: {anchor[:100]}")
    return source.replace(anchor, text, 1)


def make_probe(parent, name, syntax_only):
    out = FOCUS / name
    out.mkdir(exist_ok=True)
    proof = build.read_json(parent / "verified-build.json")
    build.check_hash(parent / "ocarina.exe", proof["sha256"])
    build.check_hash(parent / "input-manifest.json", proof["input_manifest_sha256"])
    build.check_hash(parent / "source-overlay.zip", proof["archive_sha256"])
    manifest = build.read_json(parent / "input-manifest.json")
    build.check_hash(parent / "link.rsp", manifest["link_response_sha256"])
    inherited = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
    ordered = build.read_response(parent / "link.rsp")
    selected = {str(path): inherited[str(path)] for path in ordered}
    build.check_hashes(selected)
    build.check_hashes(manifest["generated_or_external_inputs"])
    build.check_hashes(manifest["additional_link_inputs"])

    source = build.SOURCE
    with ZipFile(parent / "source-overlay.zip") as bundle:
        overrides = {name: bundle.read(name) for name in manifest["source_overlay"]}
    for name, raw in overrides.items():
        build.require(sha256(raw).hexdigest() == manifest["effective_source_inputs"][name], name)

    def original(unit):
        name = "runtime/" + unit
        if name in overrides:
            return overrides[name].decode("utf-8")
        path = source / name
        build.check_hash(path, manifest["effective_source_inputs"][name])
        return path.read_text(encoding="utf-8")

    probe = original("vk_exec_probe.c")
    probe = hook(probe, "int probe_vkexec(void) {", "#include \"focused_compute_probe.inc\"\n\nint probe_vkexec(void) {")
    probe = hook(probe, "    uint64_t first = 0, last = 0;", """    const char *focused_mode = getenv("NX2NAVI_PROBE_CUSTODY");
    if (focused_mode) {
        int bad = focused_playable_test(b, guest, (unsigned)atoi(focused_mode));
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
    uint64_t first = 0, last = 0;""")
    overrides["runtime/vk_exec_probe.c"] = probe.encode()

    execute = original("vk_exec.c")
    execute = hook(execute, "    return ex->recorded - part_start;   // what the last part holds",
        "    extern int focused_compute_finish_recording(int recorded);\n"
        "    return focused_compute_finish_recording(ex->recorded - part_start);")
    overrides["runtime/vk_exec.c"] = execute.encode()

    draw = original("vk_exec_draw.c")
    draw = hook(draw, "static void op_dispatch(VkExec *ex, const p_dispatch *d) {",
        '#include "focused_compute_issue.inc"\n\nstatic void op_dispatch(VkExec *ex, const p_dispatch *d) {')
    for call, opcode in (("vkCmdDispatch(ex->cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);", "OP_DISPATCH"),
                         ("vkCmdDispatchIndirect(ex->cb, ip.buffer, ip.offset);", "OP_DISPATCH_IND")):
        draw = hook(draw, f"    {call}", f"    focused_compute_issue_record(ex, info, {opcode}, 0);\n    {call}")
    overrides["runtime/vk_exec_draw.c"] = draw.encode()

    texture = original("vk_texture.c")
    texture += """
void focused_texture_retire(const tex_t *texture, VkImage expected) {
    TexKey key;
    make_key(texture, &key);
    lock();
    Tex *entry = nvn_hm_get(&by_key, &key);
    if (!entry || entry->pub.image != expected || entry->released)
        rt_fatal("held-rgba8 probe could not find the exact texture to retire");
    drop_tex(entry, DROP_OVERWRITTEN);
    unlock();
}
"""
    overrides["runtime/vk_texture.c"] = texture.encode()

    has_custody = "runtime/vk_native_custody_memory.inc" in overrides
    units = ["vk_exec_probe", "vk_exec_draw", "vk_exec", "vk_texture"]
    if has_custody:
        memory = original("vk_memory.c")
        memory = hook(memory, "static void destroy_dead(VkCtx *c, const Dead *d) {",
            "static VkImage focused_retired_image;\n"
            "static int focused_retired_views, focused_destroyed;\n"
            "static void destroy_dead(VkCtx *c, const Dead *d) {")
        memory = hook(memory, "    if (d->destroyed) d->destroyed(d->context);",
            "    if (d->handle == (uint64_t)(uintptr_t)focused_retired_image && d->kind == DEAD_IMAGE_VMA)\n"
            "        __atomic_store_n(&focused_destroyed, 1, __ATOMIC_RELEASE);\n"
            "    if (d->destroyed) d->destroyed(d->context);")
        memory += """
int focused_native_snapshot(VkImage image, VkNativeImageFact *fact) {
    native_image_lock();
    const VkNativeImageHold *hold = *native_image_link(image);
    if (hold) *fact = hold->fact;
    plat_rmutex_unlock(&cmd_lock);
    return hold != NULL;
}

int focused_native_uses(VkImage image) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    for (int i = 0; !hold && i < ndead; ++i)
        if (dead[i].handle == (uint64_t)(uintptr_t)image && dead[i].kind == DEAD_IMAGE_VMA)
            hold = dead[i].native;
    int uses = hold ? (int)hold->uses : -1;
    plat_rmutex_unlock(&cmd_lock);
    return uses;
}

int focused_native_retire_pending(VkImage image, int track, uint64_t *timeline) {
    native_image_lock();
    int views = -1;
    for (int i = 0; i < ndead; ++i) {
        const Dead *d = &dead[i];
        if (d->handle != (uint64_t)(uintptr_t)image || d->kind != DEAD_IMAGE_VMA ||
            !d->alloc || !d->native || d->native->uses != 1) continue;
        views = 0;
        for (const VkNativeRetiredView *v = d->native->views; v; v = v->next) ++views;
        *timeline = d->tl;
    }
    if (track) {
        focused_retired_image = image;
        focused_retired_views = views;
    }
    plat_rmutex_unlock(&cmd_lock);
    return views;
}

int focused_native_destroyed(void) {
    return focused_retired_views >= 2 && __atomic_load_n(&focused_destroyed, __ATOMIC_ACQUIRE);
}
"""
        overrides["runtime/vk_memory.c"] = memory.encode()
        units.append("vk_memory")

    has_effects = "runtime/vk_native_effects.h" in overrides
    if has_effects:
        transfer = original("vk_exec_xfer.c")
        transfer = hook(transfer, "    case OP_CLEAR_BUF: clear_buf(ex, payload); break;",
            "    case OP_CLEAR_BUF: {\n"
            "        extern void focused_compute_mark_opaque(uint64_t);\n"
            "        int recorded = ex->recorded;\n"
            "        clear_buf(ex, payload);\n"
            "        if (ex->recorded > recorded) focused_compute_mark_opaque(((const p_clear_buf *)payload)->addr);\n"
            "        break;\n"
            "    }")
        overrides["runtime/vk_exec_xfer.c"] = transfer.encode()
        units.append("vk_exec_xfer")

    for name, file in (("focused_compute_probe.inc", "probe.inc"), ("focused_compute_reader.inc", "compute_reader.inc"),
                       ("focused_compute_issue.inc", "issue.inc"), ("focused_compute_issue.h", "issue.h")):
        overrides["runtime/" + name] = (FOCUS / file).read_bytes()

    assembler = REPO / "tools/make_dlaa_mask.py"
    marker = runpy.run_path(str(REPO / "tools/check_content.py"))["GENERATED_MARKER"]
    seed_proof = build.read_json(strict.PARENT / "verified-build.json")
    seed_manifest = build.read_json(strict.PARENT / "overlay.json")
    marker_source, = [Path(item["external-contents"]) for item in seed_manifest["roots"]
                      if Path(item["name"]).name == "indirect_image_probe_spv.h"]
    build.check_hash(strict.PARENT / "verified-build.json", strict.PARENT_MANIFEST)
    build.check_hash(strict.PARENT / "overlay.json", seed_proof["vfs_sha"])
    build.check_hash(marker_source, seed_proof["source_input_sha"]["runtime/indirect_image_probe_spv.h"])
    spv = out / "focused_compute_reader_spv.h"
    shaders.generate(spv, assembler, marker_source, marker)
    overrides["runtime/focused_compute_reader_spv.h"] = spv.read_bytes()

    roots = []
    for name, data in sorted(overrides.items()):
        target = out / "inputs" / name
        build.materialize(target, data)
        roots.append({"type": "file", "name": (source / name).as_posix(), "external-contents": target.as_posix()})
    overlay = out / "overlay.json"
    build.write_json(overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    objects = out / "objects"
    objects.mkdir(exist_ok=True)
    commands, replacements = {}, {}
    template = build.read_json(build.HYBRID / "input-manifest.json")["compile"]["vk_texture.c"]
    env = build.link_environment(manifest)
    for unit in units:
        obj, = [path for path in ordered if path.name == ("rt_" + unit + ".o")]
        command = template.copy()
        command[1:1] = [f"-DFOCUSED_NATIVE_CUSTODY={int(has_custody)}", f"-DFOCUSED_NATIVE_EFFECTS={int(has_effects)}"]
        command[command.index("-ivfsoverlay") + 1] = str(overlay)
        command[command.index("-o") + 1] = str(objects / obj.name)
        command[-1] = str(source / "runtime" / (unit + ".c"))
        if syntax_only:
            at = command.index("-o")
            command[at:at + 2] = ["-fsyntax-only"]
            command.remove("-c")
        commands[unit] = command
        replacements[obj] = objects / obj.name
    with ThreadPoolExecutor(max_workers=3) as pool:
        list(pool.map(lambda command: subprocess.run(command, cwd=out, env=env, check=True), commands.values()))
    if syntax_only:
        return

    build.OUT = out
    link_flags = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    exe, link, map_file, rsp, libraries = build.link_candidate({**manifest, "link": link_flags}, ordered, replacements, env)
    build.require(libraries == manifest["additional_link_inputs"], "Native fixture changed inherited libraries")
    final = out / "ocarina.exe"
    exe.replace(final)
    build.check_hashes(selected)
    build.check_hash(parent / "ocarina.exe", proof["sha256"])
    artifact = {"exe_sha256": build.file_hash(final), "parent_exe_sha256": proof["sha256"],
                "parent_archive_sha256": proof["archive_sha256"], "compile": commands, "link": link,
                "verified_atomic_source_sha256": build.file_hash(marker_source), "assembler_sha256": build.file_hash(assembler),
                "source_overlay": {name: sha256(raw).hexdigest() for name, raw in overrides.items()},
                "reused_objects": selected, "rebuilt_objects": {str(p): build.file_hash(p) for p in replacements.values()},
                "response_sha256": build.file_hash(rsp), "link_map_sha256": build.file_hash(map_file)}
    build.write_json(out / "verified-probe.json", artifact)
    print(f"Built native custody fixture {artifact['exe_sha256']} from {proof['sha256']}", flush=True)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--syntax", action="store_true")
    cli.add_argument("--reference", action="store_true", help="use exact stage 06 for fixture source control")
    cli.add_argument("--label", default=None)
    args = cli.parse_args()
    make_probe(reference if args.reference else STAGE, args.label or "candidate", args.syntax)

