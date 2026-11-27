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
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
PARENT = BUILD / "resource-core-hybrid-volume-material-on-area"
PARENT_SHA = "db8c09cd6d7b100d517a1db7efc32787a6297764012dec3157dc4de8b80feda9"
NATIVE = HERE / "native-on-db8c-reader-trace"
UNITS = ("resource_core_registry.c", "vk_exec_draw.c", "vk_exec.c", "vk_exec_xfer.c", "vk_memory.c",
         "vk_texture.c", "vk_exec_probe.c")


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
    for read in (row for row in rows if row["role"] == "image-read"):
        for write in writes:
            if all(read[key] == write[key] for key in ("image", "owner", "birth", "mapping", "format")) and all(
                read["prior_" + key] == write[key] for key in ("scene", "ordinal", "part")
            ) and int(read["view"], 16) and int(write["view"], 16):
                joins.append({"write": write, "read": read})
    return writes, joins


def add_fixture_observers(payload):
    def replace(name, before, after):
        path = f"runtime/{name}"
        text = payload[path].decode("utf-8").replace("\r\n", "\n")
        assert text.count(before) == 1, name
        payload[path] = text.replace(before, after).encode("utf-8")

    replace("vk_texture.c", "    VkMemSpan sp;\n    if (!pool_fits(e, &req, guest_size, &sp)) return 0;", """    VkMemSpan sp = {0};
    const int fixture_fits = pool_fits(e, &req, guest_size, &sp);
    if (e->pub.width == 32 && e->pub.height == 16)
        rt_log("fixture storage carrier: guest=%#llx required-bytes=%llu alignment=%llu memory-types=%#x "
               "guest-bytes=%llu allocation-offset=%llu has-carrier=%d fits=%d",
            (unsigned long long)e->pub.addr, (unsigned long long)req.size, (unsigned long long)req.alignment,
            req.memoryTypeBits, (unsigned long long)guest_size, (unsigned long long)sp.alloc_offset,
            sp.alloc != NULL, fixture_fits);
    if (!fixture_fits) return 0;""")
    replace("vk_compute_storage_draw.inc",
        "    if (!cx->original_direct_compute || info->pool || ex->tonemap_extent.width || vk_dlaa_swap_img) return;",
        """    rt_log("fixture storage descriptor scope: direct=%d pool=%d bindings=%u",
        cx->original_direct_compute, !!info->pool, info->n_bindings);
    if (!cx->original_direct_compute || info->pool || ex->tonemap_extent.width || vk_dlaa_swap_img) return;""")
    replace("vk_compute_storage_draw.inc", "        if (!handle || !image || !capture || capture->image.image != image ||", """        rt_log("fixture storage writer binding: slot=%d flags=%#x image=%p view=%p capture=%p layout=%u",
            r->slot, r->flags, (void *)image, (void *)descriptor->imageView, (void *)capture, descriptor->imageLayout);
        if (!handle || !image || !capture || capture->image.image != image ||""")
    replace("vk_compute_storage_draw.inc", "        const VkImageSubresourceRange base = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};", """        rt_log("fixture storage selected view: exact=%d format=%u", exact, format);
        const VkImageSubresourceRange base = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};""")
    replace("vk_compute_storage_draw.inc", "        use = handle && vk_texture_compute_storage_read_locked(NVN_HANDLE_TEX(handle),read,ex->fence,0,NULL,NULL,NULL);", """        use = handle && vk_texture_compute_storage_read_locked(NVN_HANDLE_TEX(handle),read,ex->fence,0,NULL,NULL,NULL);
        rt_log("fixture storage reader binding: slot=%d type=%u handle=%#llx prospective=%d cut=%llu/%llu",
            b->res->slot, b->type, (unsigned long long)handle, use,
            (unsigned long long)read.scene, (unsigned long long)read.ordinal);""")
    replace("vk_compute_storage_draw.inc", "    if (!actual || !compute_storage_view_exact(plane->recipe.image, actual, plane->recipe.format)) return 0;", """    const int fixture_exact = actual && compute_storage_view_exact(plane->recipe.image, actual, plane->recipe.format);
    rt_log("fixture storage reader view: image=%p view=%p exact=%d", (void *)plane->recipe.image, (void *)actual, fixture_exact);
    if (!fixture_exact) return 0;""")
    replace("vk_compute_storage_texture.inc", "    int ready = entry && image == entry->pub.image && format == entry->pub.format;", """    int ready = entry && image == entry->pub.image && format == entry->pub.format;
    rt_log("fixture storage texture entry: id=%d ready=%d bound=%d", id, ready, entry ? entry->pub.bound : 0);""")
    replace("vk_compute_storage_texture.inc", "            ready = vk_native_compute_storage_ready(&write,&prior,&seed);", """            ready = vk_native_compute_storage_ready(&write,&prior,&seed);
            rt_log("fixture storage prepared seed: ready=%d previous=%llu seed=%llu/%llu", ready,
                (unsigned long long)prior.version, (unsigned long long)seed.scene, (unsigned long long)seed.ordinal);""")
    replace("vk_compute_storage_texture.inc", "    if (!entry || !rc_registry_position_valid(read) || fence != vk_exec_recording_fence()) return 0;", """    rt_log("fixture storage reader entry: id=%d live=%d take=%d requested-fence=%llu active-fence=%llu",
        id, entry != NULL, take, (unsigned long long)fence, (unsigned long long)vk_exec_recording_fence());
    if (!entry || !rc_registry_position_valid(read) || fence != vk_exec_recording_fence()) return 0;""")
    replace("vk_compute_storage_memory.inc", "    RcRegistryNativeAttachment version;\n    int ready = p", """    RcRegistryNativeAttachment version = {0};
    int ready = p""")
    replace("vk_compute_storage_memory.inc", "    if (ready) *out = (VkComputeStorageRead){.plane=*p, .producer=version};", """    rt_log("fixture storage reader lineage: image=%p owner=%llu birth=%llu mapping=%llu wanted-mapping=%llu "
           "storage-cut=%llu/%llu current-part=%llu seen-version=%llu seen-completed=%d topology=%llu/%llu ready=%d",
        (void *)image, (unsigned long long)(p ? p->owner.id : 0), (unsigned long long)(p ? p->birth : 0),
        (unsigned long long)(p ? p->interval.mapping : 0), (unsigned long long)mapping->interval.mapping,
        (unsigned long long)(hold ? hold->storage_output.scene : 0),
        (unsigned long long)(hold ? hold->storage_output.ordinal : 0), (unsigned long long)recording.part,
        (unsigned long long)version.version, version.completed, (unsigned long long)(p ? p->topology : 0),
        (unsigned long long)vk_native_effect_topology(), ready);
    if (ready) *out = (VkComputeStorageRead){.plane=*p, .producer=version};""")
    replace("vk_compute_storage_memory.inc", "        vk_upload_progress(NULL, &completed);", """        vk_upload_progress(NULL, &completed);
        rt_log("fixture storage completed zero: required=%llu completed=%llu init=%llu/%llu read=%llu/%llu",
            (unsigned long long)hold->fact.init_upload, (unsigned long long)completed,
            (unsigned long long)hold->fact.init_position.scene, (unsigned long long)hold->fact.init_position.ordinal,
            (unsigned long long)read.scene, (unsigned long long)read.ordinal);""")
    replace("vk_native_image_plane_memory.inc",
        "    if (hold->plane.owner.id)\n        rc_registry_native_attachment_finish(rc_registry_runtime(), plane_binding(hold), batch, handed);",
        """    if (rc_registry_position_valid(hold->storage_output))
        rt_log("fixture storage retire: part=%llu handed=%d image=%p output=%llu/%llu", (unsigned long long)batch,
            handed, (void *)hold->image, (unsigned long long)hold->storage_output.scene,
            (unsigned long long)hold->storage_output.ordinal);
    if (hold->plane.owner.id)
        rc_registry_native_attachment_finish(rc_registry_runtime(), plane_binding(hold), batch, handed);""")


def build():
    assert NATIVE.resolve() == NATIVE and not NATIVE.exists()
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
    recipe["compile_units"].__globals__["OUT"] = NATIVE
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
            case = NATIVE / f"case-{mode}"
            case.mkdir()
            profile = case / "profile"
            profile.mkdir()
            log = case / "probe.log"
            with log.open("wb") as output:
                result = subprocess.run([str(exe), "--profile", str(profile), "--probe-vkexec"],
                                        cwd=NATIVE, stdout=output, stderr=subprocess.STDOUT, timeout=70,
                                        env=dict(env, NX2NAVI_PROBE_DIRECT_STORAGE=str(mode)))
            raw = log.read_text(encoding="utf-8", errors="replace")
            issued = [line for line in raw.splitlines() if "compute-storage issued " in line]
            oracle = [line for line in raw.splitlines() if "focused-compute-storage: pass" in line]
            writes, joins = held_read_joins(issued)
            identity_passed = bool(joins)
            if mode == 3:
                identity_passed = len(writes) >= 2 and len(joins) == 1 and joins[0]["write"] == writes[0]
            elif mode == 4:
                identity_passed = not joins
            elif mode == 5:
                identity_passed = any(item["write"]["part"] == item["read"]["part"] for item in joins)
            passed = result.returncode == 0 and len(oracle) == 1 and bool(writes) and identity_passed
            write(case / "run.json", {"mode": mode, "executable": proof["exe_sha256"], "parent": PARENT_SHA,
                                      "passed": passed, "exit_code": result.returncode, "log_sha256": digest(log),
                                      "numeric_oracle": oracle, "issued": issued, "producer_reader_joins": joins,
                                      "validation_layer_unavailable": "VK_LAYER_KHRONOS_validation is not installed" in raw})
            print(f"Mode {mode}: {'passed' if passed else 'failed'}", flush=True)
            if not passed:
                raise RuntimeError(f"Typed compute fixture failed. See {log}")
    finally:
        run_game.release_gpu_lock(lock)
    assert digest(exe) == proof["exe_sha256"]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("build", "run"))
    parser.add_argument("cases", nargs="*", type=int)
    args = parser.parse_args()
    if any(case not in range(1, 6) for case in args.cases):
        parser.error("case numbers must be 1 through 5")
    if args.mode == "build":
        build()
    else:
        run(args.cases or (2, 1, 3, 4, 5))
