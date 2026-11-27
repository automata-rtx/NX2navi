"""Keep the accepted C0 and sampler probes runnable in the same private derivative."""

from pathlib import Path
import runpy

FOCUS = Path(__file__).resolve().parent
BUILD = FOCUS.parents[1]
REPO = BUILD.parent
C0 = BUILD / "resource-core-hybrid-09/focused-native"
SAMPLER = BUILD / "resource-core-hybrid-08/focused-native"


def augment(out, original, source, one, overrides):
    start = "int probe_vkexec(void) {"
    probe = one(original("vk_exec_probe.c"), start,
         '#include "focused_c0_probe.inc"\n#define FOCUSED_SAMPLER_CORE 1\n'
         '#include "focused_sampler_probe.inc"\n\n' + start)
    scope = '''    const char *regular = getenv("NX2NAVI_PROBE_FOCUSED_REGULAR");'''
    probe = one(probe, scope, """    const int c0 = getenv("NX2NAVI_PROBE_FOCUSED_C0") != NULL;
    const int sampler = getenv("NX2NAVI_PROBE_SAMPLER_PUBLICATION") != NULL;
    if (c0 || sampler) {
        const int bad = c0 ? focused_native_c0(b, guest) : focused_sampler_test(b, guest);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
""" + scope)
    source("vk_exec_probe.c", probe)
    execute = one(original("vk_exec.c"), "    return focused_regular_finish_recording(ex->recorded - part_start);", """
    extern int focused_c0_finish_recording(int);
    extern int focused_sampler_finish_recording(int, uint64_t);
    int focus = focused_regular_finish_recording(ex->recorded - part_start);
    focus = focused_c0_finish_recording(focus);
    return focused_sampler_finish_recording(focus, ex->fence);""")
    source("vk_exec.c", execute)
    submit = one(original("vk_sync.c"), "    focused_regular_queue_part(fence, focus_part);",
          "    focused_regular_queue_part(fence, focus_part);\n"
          "    extern void focused_c0_queue_part(uint64_t, int);\n"
          "    focused_c0_queue_part(fence, focus_part);")
    source("vk_sync.c", submit)

    recipe_entry = "static int native_output_module_recipe(const uint32_t *words, uint64_t count) {"
    pipeline = one(original("vk_pipeline.c"), recipe_entry, recipe_entry + """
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
    report = one(original("vk_native_output_texture.inc"),
                 "use->reported = native_output_sample()", "use->reported = 1")
    source("vk_native_output_texture.inc", report)
    read = one(original("vk_native_output_read.inc"),
                "    if (__atomic_exchange_n(&sampled, window, __ATOMIC_RELAXED) == window) return;",
                "    (void)sampled; (void)window;")
    source("vk_native_output_read.inc", read)

    reader = (C0 / "reader.inc").read_text(encoding="utf-8")
    draw = original("vk_exec_draw.c")
    bind = "static void bind_resources(VkExec *ex, const VkPipeInfo *info, uint32_t native_opcode) {"
    draw = one(draw, bind, reader + "\n" + bind)
    capture_anchor = "    if (native_opcode == OP_DISPATCH) native_output_capture(ex, info, d);"
    draw = one(draw, capture_anchor, capture_anchor + "\n    focused_c0_reader_pack(ex, info, d);")
    actual_draw = "    if (vk_gpu_output_observer_on()) gpu_output_issued(ex, OP_DRAW_IDX, ex->dc->B.st.fs);"
    draw = one(draw, actual_draw, "    focused_c0_reader_consume(ex);\n" + actual_draw)

    draw = one(draw, '#include "vk_sampler_pool_observer_draw.inc"',
               '#define FOCUSED_SAMPLER_CORE 1\n#include "focused_sampler_issue.inc"\n'
               '#include "vk_sampler_pool_observer_draw.inc"')
    wanted = "    SamplerSelection wanted = sampler_publication_capture(ex, info);"
    draw = one(draw, wanted, "    extern void focused_sampler_before_op(unsigned);\n"
                           "    focused_sampler_before_op(OP_DRAW);\n" + wanted)
    source("vk_exec_draw.c", draw)
    descriptor = "        vkUpdateDescriptorSets(vk_ctx()->device, 1, &write, 0, NULL);"
    publication = one(original("vk_sampler_publication_draw.inc"), descriptor, descriptor +
                      "\n        focused_sampler_descriptor_written(index, descriptors[FOCUSED_SAMPLER_CELL].sampler);")
    source("vk_sampler_publication_draw.inc", publication)
    observer = original("vk_sampler_pool_observer_draw.inc")
    for tail, action in (("rotate(int index)", "focused_sampler_set_rotate(index)"),
                         ("bind(const VkExec *ex, int index, VkDescriptorSet set)", "focused_sampler_set_bind(ex, index, set)"),
                         ("issued(const VkExec *ex)", "focused_sampler_set_issued(ex)")):
        anchor = "static void sampler_pool_observer_" + tail + " {"
        observer = one(observer, anchor, f"{anchor}\n    {action};")
    source("vk_sampler_pool_observer_draw.inc", observer)

    c0_shader = runpy.run_path(str(C0 / "make_c0_probe.py"))
    sampler_shader = runpy.run_path(str(SAMPLER / "make_sampler_probe.py"))
    c0_header = out / "focused_c0_probe_spv.h"
    sampler_header = out / "focused_sampler_fraction_spv.h"
    c0_hashes = c0_shader["generate"](c0_header)
    sampler_hashes = sampler_shader["generate"](sampler_header, REPO)
    for name, path in (("focused_c0_probe.inc", C0 / "probe.inc"), ("focused_c0_probe_spv.h", c0_header),
                       ("focused_sampler_probe.inc", SAMPLER / "probe.inc"), ("focused_sampler_issue.inc", SAMPLER / "issue.inc"),
                       ("focused_sampler_issue.h", SAMPLER / "issue.h"), ("focused_sampler_fraction_spv.h", sampler_header)):
        overrides["runtime/" + name] = path.read_bytes()
    return {"C0": c0_hashes, "sampler": sampler_hashes}
