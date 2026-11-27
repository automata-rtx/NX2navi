"""Build the private Stage 09 C0/Vk122 witness from verified inputs."""
import argparse
from pathlib import Path, PurePosixPath
import runpy
from zipfile import ZIP_DEFLATED, ZipFile

FOCUS = Path(__file__).resolve().parent
STAGE = FOCUS.parent
RECIPE = runpy.run_path(str(STAGE / "build_candidate.py"))
SHADER = runpy.run_path(str(FOCUS / "make_c0_probe.py"))
UNITS = {"vk_exec_probe.c", "vk_exec.c", "vk_exec_draw.c", "vk_memory.c", "vk_pipeline.c", "vk_sync.c", "vk_texture.c"}


def one(source, anchor, insertion):
    RECIPE["require"](source.count(anchor) == 1, f"Unexpected focused hook inventory for {anchor[:100]}")
    return source.replace(anchor, insertion, 1)


def stage(out, syntax):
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
        for name in read(STAGE / "lane.json")["files"]:
            payloads[name] = (STAGE / "lane" / name).read_bytes()

    def original(name):
        if "runtime/" + name in payloads:
            return payloads["runtime/" + name].decode("utf-8")
        path = RECIPE["SOURCE"] / "runtime" / name
        check(path, manifest["effective_source_inputs"]["runtime/" + name])
        return path.read_text(encoding="utf-8")

    def source(name, data):
        payloads["runtime/" + name] = data.encode("utf-8")

    probe = one(original("vk_exec_probe.c"), "int probe_vkexec(void) {",
                '#include "focused_c0_probe.inc"\n\nint probe_vkexec(void) {')
    probe = one(probe, "    uint64_t first = 0, last = 0;", """    if (getenv("NX2NAVI_PROBE_FOCUSED_C0")) {
        const int bad = focused_native_c0(b, guest);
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
         "    extern int focused_c0_finish_recording(int);\n"
         "    return focused_c0_finish_recording(ex->recorded - part_start);"))
    submit = one(original("vk_sync.c"), "    uint32_t ncbi = part_list(cbi, pro, s->cb, recorded);",
        "    uint32_t ncbi = part_list(cbi, pro, s->cb, recorded);\n"
        "    extern void focused_c0_queue_part(uint64_t, int);\n"
        "    int focus_part = 0;\n"
        "    for (uint32_t i = 0; i < ncbi; ++i) focus_part |= cbi[i].commandBuffer == s->cb;\n"
        "    focused_c0_queue_part(fence, focus_part);")
    source("vk_sync.c", submit)
    pipeline = original("vk_pipeline.c")
    recipe_entry = "static int native_output_module_recipe(const uint32_t *words, uint64_t count) {"
    pipeline = one(pipeline, recipe_entry, recipe_entry + """
    if (count == sizeof focused_c0_store_spv / sizeof *focused_c0_store_spv &&
        !memcmp(words, focused_c0_store_spv, sizeof focused_c0_store_spv)) return VK_NATIVE_OUTPUT_P102;""")
    source("vk_pipeline.c", '#include "focused_c0_probe_spv.h"\n' + pipeline)
    source("vk_memory.c", original("vk_memory.c") + """
int focused_c0_image_fact(VkImage image, VkNativeImageFact *fact) {
    native_image_lock();
    const VkNativeImageHold *hold = *native_image_link(image);
    if (hold) *fact = hold->fact;
    plat_rmutex_unlock(&cmd_lock);
    return hold != NULL;
}
""")

    capture = original("vk_native_output_draw.inc")
    capture = one(capture, "    memcpy(result->words, words, sizeof words);",
        "    memcpy(result->words, words, sizeof words);\n"
        "    extern void focused_c0_after_packet(uint8_t *, VkDescriptorBufferInfo, const int32_t *);\n"
        "    focused_c0_after_packet(ex->cs_push, packet, words);")
    source("vk_native_output_draw.inc", capture)
    report = original("vk_native_output_texture.inc")
    report = one(report, "use->reported = native_output_sample()", "use->reported = 1")
    source("vk_native_output_texture.inc", report)
    reader = original("vk_native_output_read.inc")
    reader = one(reader, "    if (__atomic_exchange_n(&sampled, window, __ATOMIC_RELAXED) == window) return;",
                 "    (void)sampled; (void)window;")
    source("vk_native_output_read.inc", reader)

    observe = (FOCUS / "reader.inc").read_text(encoding="utf-8")
    draw = original("vk_exec_draw.c")
    draw = one(draw, "static void bind_resources(VkExec *ex, const VkPipeInfo *info, uint32_t native_opcode) {",
        observe + "\nstatic void bind_resources(VkExec *ex, const VkPipeInfo *info, uint32_t native_opcode) {")
    draw = one(draw, "    if (native_opcode == OP_DISPATCH) native_output_capture(ex, info, d);",
        "    if (native_opcode == OP_DISPATCH) native_output_capture(ex, info, d);\n"
        "    focused_c0_reader_pack(ex, info, d);")
    draw = one(draw, "    if (vk_gpu_output_observer_on()) gpu_output_issued(ex, OP_DRAW_IDX, ex->dc->B.st.fs);",
        "    focused_c0_reader_consume(ex);\n"
        "    if (vk_gpu_output_observer_on()) gpu_output_issued(ex, OP_DRAW_IDX, ex->dc->B.st.fs);")
    source("vk_exec_draw.c", draw)
    payloads["runtime/focused_c0_probe.inc"] = (FOCUS / "probe.inc").read_bytes()
    out.mkdir(parents=True, exist_ok=True)
    generated = out / "focused_c0_probe_spv.h"
    shader_hashes = SHADER["generate"](generated)
    payloads["runtime/focused_c0_probe_spv.h"] = generated.read_bytes()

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
        print("Focused C0 derivative syntax verified against the exact Stage 09 lane")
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
        for item in ("stage.py", "make_c0_probe.py", "probe.inc", "reader.inc"):
            bundle.write(FOCUS / item, item)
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
        "canonical_shader": SHADER["CANONICAL_SHA"],
        "synthetic_shaders": shader_hashes,
        "changed_objects": {str(item): digest(item) for item in replacements.values()},
        "compile": commands, "link": command,
    })
    print(f"Verified private C0 derivative {digest(exe)} from candidate {proof['sha256']}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--syntax", action="store_true")
    options = parser.parse_args()
    stage(FOCUS / ("syntax" if options.syntax else "driver"), options.syntax)
