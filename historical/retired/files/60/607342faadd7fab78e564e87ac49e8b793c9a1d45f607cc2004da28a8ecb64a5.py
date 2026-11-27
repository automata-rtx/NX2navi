"""Build the private Stage 11 image plane and retained regression witnesses from verified inputs."""
import argparse
from pathlib import Path, PurePosixPath
import runpy
from zipfile import ZIP_DEFLATED, ZipFile

FOCUS = Path(__file__).resolve().parent
STAGE = FOCUS.parent
RECIPE = runpy.run_path(str(STAGE / "build_candidate.py"))
REGULAR = STAGE.parent / "resource-core-hybrid-10c/focused-native"
SHADER = runpy.run_path(str(REGULAR / "make_regular_probe.py"))
PROBE_REGRESSIONS = runpy.run_path(str(REGULAR / "regressions.py"))
IMAGE_REGRESSIONS = runpy.run_path(str(FOCUS / "image_regressions.py"))
UNITS = {"vk_exec_probe.c", "vk_exec.c", "vk_exec_draw.c", "vk_sync.c", "vk_usnap.c",
         "vk_memory.c", "vk_pipeline.c", "vk_texture.c", "vk_exec_xfer.c"}


def one(source, anchor, insertion):
    RECIPE["require"](source.count(anchor) == 1, f"Unexpected focused hook inventory for {anchor[:100]}")
    return source.replace(anchor, insertion, 1)


def stage(out, syntax, syntax_lane):
    read = RECIPE["read_json"]
    check = RECIPE["check_hash"]
    require = RECIPE["require"]
    parent = RECIPE["PREVIOUS"] if syntax else STAGE
    proof = read(parent / "verified-build.json")
    check(parent / "ocarina.exe", proof["sha256"])
    check(parent / "input-manifest.json", proof["input_manifest_sha256"])
    check(parent / "source-overlay.zip", proof["archive_sha256"])
    manifest = read(parent / "input-manifest.json")
    check(parent / "link.rsp", manifest["link_response_sha256"])
    order = RECIPE["read_response"](parent / "link.rsp")
    expected = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
    selected = {str(obj): expected[str(obj)] for obj in order}
    for inputs in (selected, manifest["generated_or_external_inputs"], manifest["additional_link_inputs"]):
        RECIPE["check_hashes"](inputs)

    with ZipFile(parent / "source-overlay.zip") as bundle:
        payloads = {name: bundle.read(name) for name in manifest["source_overlay"]}
    for name, data in payloads.items():
        require(RECIPE["sha256"](data).hexdigest() == manifest["effective_source_inputs"][name], name)
    if syntax:
        for name in read(syntax_lane / "lane.json")["files"]:
            payloads[name] = (syntax_lane / "lane" / name).read_bytes()

    def original(name):
        if "runtime/" + name in payloads:
            return payloads["runtime/" + name].decode("utf-8")
        path = RECIPE["SOURCE"] / "runtime" / name
        check(path, manifest["effective_source_inputs"]["runtime/" + name])
        return path.read_text(encoding="utf-8")

    def source(name, data):
        payloads["runtime/" + name] = data.encode("utf-8")

    probe = one(original("vk_exec_probe.c"), "int probe_vkexec(void) {",
                '#include "focused_regular_probe.inc"\n\nint probe_vkexec(void) {')
    probe = one(probe, "    uint64_t first = 0, last = 0;", """    const char *regular = getenv("NX2NAVI_PROBE_FOCUSED_REGULAR");
    if (regular) {
        const int bad = focused_regular_probe(b, guest, regular);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
    uint64_t first = 0, last = 0;""")
    source("vk_exec_probe.c", probe)
    source("vk_exec.c", one(original("vk_exec.c"), "    return ex->recorded - part_start;   // what the last part holds",
         "    extern int focused_regular_finish_recording(int);\n"
         "    return focused_regular_finish_recording(ex->recorded - part_start);"))
    submit = one(original("vk_sync.c"), "    uint32_t ncbi = part_list(cbi, pro, s->cb, recorded);",
        "    uint32_t ncbi = part_list(cbi, pro, s->cb, recorded);\n"
        "    extern void focused_regular_queue_part(uint64_t, int);\n"
        "    int focus_part = 0;\n"
        "    for (uint32_t i = 0; i < ncbi; ++i) focus_part |= cbi[i].commandBuffer == s->cb;\n"
        "    focused_regular_queue_part(fence, focus_part);")
    source("vk_sync.c", submit)

    snapshots = original("vk_usnap.c")
    snapshots = one(snapshots, "    Arena *a = arena_reuse(need);",
        "    Arena *a = arena_reuse(need);\n    const int focused_reused = a != NULL;")
    snapshots = one(snapshots, "    a->prefilled = seed.bytes != NULL;",
        """    a->prefilled = seed.bytes != NULL;
    if (fence)
        printf("focused-regular: arena scene=%llu buffer=%p bytes=%llu reused=%d\u005cn",
               (unsigned long long)fence, (void *)a->buf, (unsigned long long)a->size, focused_reused);
""")
    snapshots += """
unsigned focused_regular_arena_reclaim(void) {
    RcAdmissionVector needed = {{0}};
    needed.amount[RC_BUDGET_COMMIT] = 1;
    const unsigned n = arena_reclaim(NULL, &needed);
    printf("focused-regular: arena-reclaimed count=%u\u005cn", n);
    return n;
}
"""
    source("vk_usnap.c", snapshots)

    convert = original("vk_regular_buffer_draw.inc")
    capture = "        regular_index_widen(payload, original, bytes, restart);\n        mem_regular_read_release();"
    convert = one(convert, capture, capture +
        "\n        extern void focused_regular_after_capture(const VkRegularBufferRead *, const uint16_t *, int);"
        "\n        focused_regular_after_capture(&read, payload, 1);")
    source("vk_regular_buffer_draw.inc", convert)
    draw = original("vk_exec_draw.c")
    mark = "    binding_images_publish(ex, nd);"
    draw = one(draw, mark, mark + """
    if (info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        extern void focused_regular_bound(uint64_t, unsigned, unsigned, unsigned, VkDescriptorBufferInfo);
        for (unsigned n = 0, at = 0; n < info->n_bindings; ++n) {
            const VkPipeBinding *p = &info->bindings[n];
            if (p->kind == GFX_RES_UBO || p->kind == GFX_RES_SSBO)
                focused_regular_bound(ex->fence, p->kind, p->set, p->binding, d[at].buffer);
            at += p->count ? p->count : 1;
        }
    }
""")
    for buffer, offset, idx_type in (
        ("b", "o", "type"),
        ("sp.buffer", "sp.offset", "acquired.index_type"),
        ("sp.buffer", "sp.offset", "d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32"),
    ):
        marker = f"vkCmdBindIndexBuffer(ex->cb, {buffer}, {offset}, {idx_type});"
        draw = one(draw, marker, marker +
            "\n        extern void focused_regular_index_bound(uint64_t, VkBuffer, VkDeviceSize, VkIndexType);"
            f"\n        focused_regular_index_bound(ex->fence, {buffer}, {offset}, {idx_type});")
    vertex_bind = "    vkCmdBindVertexBuffers2(ex->cb, 0, 17, vb, vo, vsz, dyn ? NULL : vstr);"
    draw = one(draw, vertex_bind, vertex_bind + """
    extern void focused_regular_vertex_bound(uint64_t, uint64_t, VkBuffer, VkDeviceSize, VkDeviceSize);
    focused_regular_vertex_bound(ex->fence, ex->vbuf[0].address, vb[0], vo[0], vsz[0]);
""")
    source("vk_exec_draw.c", draw)
    fill = "        vkCmdFillBuffer(ex->cb, d.buffer, d.offset, n, p->value);"
    xfer = one(original("vk_exec_xfer.c"), fill, fill + """
        extern void focused_regular_gpu_fill(uint64_t, uint64_t, const VkMemSpan *, uint64_t);
        focused_regular_gpu_fill(ex->fence, dst, &d, n);
""")
    source("vk_exec_xfer.c", xfer)
    payloads["runtime/focused_regular_mirror.inc"] = (REGULAR / "mirror.inc").read_bytes()
    payloads["runtime/focused_regular_probe.inc"] = (REGULAR / "probe.inc").read_bytes()
    out.mkdir(parents=True, exist_ok=True)
    generated = out / "focused_regular_spv.h"
    shader_hashes = SHADER["generate"](generated)
    payloads["runtime/focused_regular_spv.h"] = generated.read_bytes()
    regressions = PROBE_REGRESSIONS["augment"](out, original, source, one, payloads)
    regressions.update(IMAGE_REGRESSIONS["augment"](out, original, source, one, payloads))

    virtual_source = RECIPE["SOURCE"]
    roots = []
    for name, data in sorted(payloads.items()):
        local = out / "inputs" / name
        RECIPE["materialize"](local, data)
        roots.append({"type": "file", "name": (virtual_source / name).as_posix(), "external-contents": local.as_posix()})
    mapping = out / "overlay.json"
    write = RECIPE["write_json"]
    write(mapping, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    hybrid = read(RECIPE["HYBRID"] / "input-manifest.json")
    env = RECIPE["link_environment"](hybrid)
    RECIPE["stage_compile_templates"](hybrid, sorted(UNITS), order)
    for name in UNITS:
        template = hybrid["compile"][name]
        object_name = "rt_" + PurePosixPath(name).stem + ".o"
        obj, = [item for item in order if item.name == object_name]
        template[template.index("-o") + 1] = str(obj)
    RECIPE["compile_units"].__globals__["OUT"] = out
    commands, replacements = RECIPE["compile_units"](hybrid, sorted(UNITS), mapping, order, env, syntax)
    if syntax:
        print("Focused image plane derivative syntax verified against the exact stage 11 lane")
        return
    link_flags = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
    built, command, _, response, libraries = RECIPE["link_candidate"](
        {**manifest, "link": link_flags}, order, replacements, env)
    require(libraries == manifest["additional_link_inputs"], "Driver fixture link inputs changed")
    digest = RECIPE["file_hash"]
    exe = out / "ocarina.exe"
    built.replace(exe)
    archive = out / "probe-sources.zip"
    with ZipFile(archive, "w", compression=ZIP_DEFLATED, compresslevel=5) as bundle:
        for item in ("stage.py", "image_regressions.py", "attachment.inc", "attachment_order.inc"):
            path = FOCUS / item
            if path.is_file():
                bundle.write(path, item)
        for item in ("make_regular_probe.py", "probe.inc", "mirror.inc", "regressions.py"):
            bundle.write(REGULAR / item, "regular/" + item)
        for name, data in sorted(payloads.items()):
            bundle.writestr(name, data)
    with ZipFile(archive) as bundle:
        require(bundle.testzip() is None, "Focused driver source overlay failed its verification")
    write(out / "verified-build.json", {
        "sha256": digest(exe),
        "pinned_candidate_sha256": proof["sha256"],
        "pinned_candidate_source_sha256": proof["archive_sha256"],
        "source_archive_sha256": digest(archive),
        "link_response_sha256": digest(response),
        "synthetic_shaders": shader_hashes, "regression_shaders": regressions,
        "changed_objects": {str(item): digest(item) for item in replacements.values()},
        "compile": commands, "link": command,
    })
    print(f"Verified private shared image plane driver {digest(exe)} from candidate {proof['sha256']}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--syntax", action="store_true")
    parser.add_argument("--integrated-lane", type=Path)
    options = parser.parse_args()
    if options.integrated_lane and not options.syntax:
        parser.error("the native link uses verified candidate source, not mutable lane inputs")
    stage(FOCUS / ("syntax" if options.syntax else "driver"), options.syntax, options.integrated_lane or STAGE)
