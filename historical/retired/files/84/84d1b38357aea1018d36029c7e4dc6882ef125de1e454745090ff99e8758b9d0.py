"""Stage only internal fallback producers, selected consumers and the native regression."""
import difflib
import hashlib
import json
from pathlib import Path
import runpy
import sys

repo = Path.cwd()
out = repo / "build/draw-fallback-preparation"
draft = out / "witness-inputs"
changes = {}
draw = (draft / "vk_exec_draw.c").read_text()
def change(s, old, new):
    if s.count(old) != 1:
        raise ValueError(f"Expected one source anchor: {old[:120]}")
    return s.replace(old, new)

draw = change(draw, "static VkExecGraphicsResult graphics_draw_select(VkExec *ex, VkExecGraphicsDraw *draw, int ordered,",
"""static VkExecGraphicsResult graphics_standins_ready(VkExec *ex, const VkPipeInfo *selected, int ordered) {
    VkResult result = vk_exec_draw_storage_standins_prepare(ex, selected, ordered);
    if (result == VK_SUCCESS) return VK_EXEC_GRAPHICS_READY;
    if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) return VK_EXEC_GRAPHICS_STOPPED;
    if (result == VK_NOT_READY && !ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    rt_log("vk: required storage-image stand-ins could not be prepared (VkResult %d)", (int)result);
    return VK_EXEC_GRAPHICS_UNAVAILABLE;
}

static VkExecGraphicsResult graphics_draw_select(VkExec *ex, VkExecGraphicsDraw *draw, int ordered,""")
draw = change(draw, """    result = graphics_pipeline_ready(ex, draw, ordered);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    result = graphics_pool_prepare(ex, draw, ordered, 1, attempted, pending);""",
"""    result = graphics_pipeline_ready(ex, draw, ordered);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    result = graphics_standins_ready(ex, draw->use.info, ordered);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    result = graphics_pool_prepare(ex, draw, ordered, 1, attempted, pending);""")
draw = change(draw, """    if (info->pool && !pool_on()) return draw_skipped(ex, mesh, SK_POOL_OFF);
    RWT_STAGE_END(work_pipeline);
    return graphics_record_state""",
"""    if (info->pool && !pool_on()) return draw_skipped(ex, mesh, SK_POOL_OFF);
    RWT_STAGE_END(work_pipeline);
    VkExecGraphicsResult standins = graphics_standins_ready(ex, info, 1);
    if (standins != VK_EXEC_GRAPHICS_READY) {
        if (standins == VK_EXEC_GRAPHICS_STOPPED) vk_exec_cancel_temporal_preparation();
        else vk_exec_required_graphics_unavailable(ex, 0, "selected compatibility storage-image stand-ins unavailable");
        return 0;
    }
    return graphics_record_state""")
draw = change(draw, """    for (unsigned i = 0; i < 3; ++i) {
        if (!infos[i]) continue;
        if (infos[i]->pool) {""",
"""    for (unsigned i = 0; i < 3; ++i) {
        if (!infos[i]) continue;
        VkExecGraphicsResult ready = graphics_standins_ready(ex, infos[i], 1);
        if (ready != VK_EXEC_GRAPHICS_READY) return ready;
        if (infos[i]->pool) {""")
draw = change(draw, """    result = graphics_pipeline_ready(ex, draw, 1);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    if (draw->use.info->pool) {""",
"""    result = graphics_pipeline_ready(ex, draw, 1);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    // The final layout is chosen after the transformed phases. Prepare its selected formats without a prefix cut
    // or a retry of those already recorded phases.
    result = graphics_standins_ready(ex, draw->use.info, 1);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    if (draw->use.info->pool) {""")
draw = change(draw, "static void op_dispatch(VkExec *ex, const p_dispatch *d) {",
"""static int dispatch_storage_standins(VkExec *ex, const VkPipeInfo *info, uint32_t opcode,
                                    uint64_t address, const VkMemSpan *indirect) {
    VkResult ready = vk_exec_draw_storage_standins_prepare(ex, info, 0);
    if (ready == VK_SUCCESS) return 1;
    if (ready == VK_NOT_READY) {
        VkMemSpanCapture *capture = indirect ? vk_mem_span_capture(address, sizeof(VkDispatchIndirectCommand), indirect) : NULL;
        if (!indirect || capture) ready = vk_exec_draw_storage_standins_prepare(ex, info, 1);
        if (ready == VK_SUCCESS && capture && !vk_mem_span_capture_current(capture, indirect))
            ready = VK_ERROR_INITIALIZATION_FAILED;
        vk_mem_span_capture_release(&capture);
        if (ready == VK_SUCCESS) return 1;
    }
    if (vk_sync_stopping() || vk_device_is_lost()) vk_exec_cancel_temporal_preparation();
    else vk_exec_required_graphics_unavailable(ex, opcode, "selected compute storage-image stand-ins or arguments unavailable");
    return 0;
}

static void op_dispatch(VkExec *ex, const p_dispatch *d) {""")
draw = change(draw, "    dispatch_direct_emit(ex, d, cs, p, info, contact_work || aa_specialized);",
"""    if (dispatch_storage_standins(ex, info, OP_DISPATCH, 0, NULL))
        dispatch_direct_emit(ex, d, cs, p, info, contact_work || aa_specialized);""")
draw = change(draw, "    dispatch_indirect_emit(ex, d, cs, p, info, ip, aa_specialized);",
"""    if (dispatch_storage_standins(ex, info, OP_DISPATCH_IND, d->ind, &ip))
        dispatch_indirect_emit(ex, d, cs, p, info, ip, aa_specialized);""")
changes["runtime/vk_exec_draw.c"] = draw
for name in ("vk_exec.c", "vk_exec.h", "vk_backend.c"):
    changes[f"runtime/{name}"] = (draft/name).read_text()

# Use one native probe bootstrap and the source's normal ordered teardown; the extra sync drain handles a test stop.
probe = (repo / "runtime/vk_exec_probe.c").read_text()
probe = change(probe, '#include "sample_restore_probe_spv.h"', '#include "sample_restore_probe_spv.h"\n#include "fallback_probe_spv.h"')
witness = (out / "fallback-witness.cpart").read_text().split("\n", 1)[1].strip()
probe = change(probe, "int probe_vkexec(void) {", witness + "\n\nint probe_vkexec(void) {")
probe = change(probe, '    const char *present_probe = cfg_get("NX2NAVI_PROBE_PRESENT_ONLY");',
              '    int fallback_only = cfg_int("NX2NAVI_PROBE_REQUIRED_FALLBACKS");\n'
              '    const char *present_probe = cfg_get("NX2NAVI_PROBE_PRESENT_ONLY");')
a = probe.index("int probe_vkexec(void)")
before, after = probe[:a], probe[a:]
match = after.index("        bad = test_pool_dispatch(b, guest);")
start = after.rindex("    if (", 0, match)
after = after[:start]+"    if (fallback_only) {\n        bad = test_required_fallbacks(b, guest);\n    } else "+after[start:].lstrip()
after = change(after, "    b->finish();\n    vk_exec_draw_mfb_stop();",
"""    b->finish();
    if (fallback_only) {
        vk_pipeline_stop_preparation();
        vk_exec_draw_mfb_stop();
        vk_sync_shutdown();
    }
    vk_exec_draw_mfb_stop();""")
after = change(after, "    long errors = vk_validation_errors_total();",
"""    long errors = vk_validation_errors_total();
    if (fallback_only) {
        printf("probe-vkexec: required typed fallbacks %s (%ld validation errors)\\n", bad || errors ? "FAILED" : "passed", errors);
        return bad || errors;
    }""")
changes["runtime/vk_exec_probe.c"] = before+after
tool = (repo / "tools/build_shaders.py").read_text()
marker = "'pool_dispatch_probe': 'make_pool_dispatch_probe.py'"
tool = change(tool, marker, marker + ",\n             'fallback_probe': 'make_fallback_probe.py'")
changes["tools/build_shaders.py"] = tool

generator = (out/"make_fallback_probe.py").read_text()
changes["tools/make_fallback_probe.py"] = generator
sys.path.insert(0,str(repo/"tools"))
generated = runpy.run_path(str(out/"make_fallback_probe.py"))["HEADER"].encode()
assert generated == (out/"fallback_probe_spv.h").read_bytes()
(out/"expected-native-header.sha256").write_text(hashlib.sha256(generated).hexdigest()+"\n")

patch = []
before = {}
for name, text in changes.items():
    path = repo / name
    exists = path.is_file()
    current = path.read_bytes() if exists else b""
    before[name] = hashlib.sha256(current).hexdigest() if exists else None
    patch.extend(difflib.unified_diff(current.decode().splitlines(True), text.splitlines(True),
                                      "a/"+name if exists else "/dev/null", "b/"+name))
(out/"integration.patch").write_bytes("".join(patch).encode())
(out/"integration-before.json").write_text(json.dumps(before,indent=2))
