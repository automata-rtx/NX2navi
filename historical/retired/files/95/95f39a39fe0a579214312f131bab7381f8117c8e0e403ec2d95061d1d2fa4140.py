import sys
"""Add the private, scope-bounded native draw-fallback proof to the draft."""
import json
from pathlib import Path

root = Path.cwd()
source_root = Path(sys.argv[1]) if len(sys.argv) > 1 else root
out = Path(__file__).resolve().parent
draft = (out / "vk_exec_draw-fallback-draft.c").read_text()
draft = draft.replace("static VkFormat twin_format(const VkTexImage *img) {",
"""static int twin_probe_force;
static uint64_t twin_probe_copies;

void vk_exec_draw_probe_force_compare(void) { twin_probe_force = 1; }
uint64_t vk_exec_draw_probe_compare_copies(void) { return twin_probe_copies; }

int vk_exec_draw_probe_typed_storage_ready(void) {
    vk_texture_lock();
    int ready = storage_dummy(DV_2D, 11) != VK_NULL_HANDLE;
    vk_texture_unlock();
    return ready;
}

static VkFormat twin_format(const VkTexImage *img) {""")
assert "static int twin_probe_force;" in draft
draft = draft.replace("return compares[i] ? VK_FORMAT_UNDEFINED : df;",
    "return compares[i] && !twin_probe_force ? VK_FORMAT_UNDEFINED : df;")
draft = draft.replace("    vk_gpu_gap_note(VK_GAP_TWIN, (uint64_t)key->width * key->height);",
    """    if (twin_probe_force) {
        twin_probe_copies++;
        rt_log("probe-vkexec: copied retained source VkImage %#llx format %d to depth VkImage %#llx format %d",
               (unsigned long long)(uintptr_t)key->source, item->source.format,
               (unsigned long long)(uintptr_t)twin, key->format);
    }
    vk_gpu_gap_note(VK_GAP_TWIN, (uint64_t)key->width * key->height);""")
assert "twin_probe_copies++;" in draft

probe = (source_root / "runtime/vk_exec_probe.c").read_text()
probe = '#include "fallback_probe_spv.h"\n' + probe
test = (out / "fallback-witness.cpart").read_text().split("\n", 1)[1]
probe = probe.replace("int probe_vkexec(void) {", test + "\nint probe_vkexec(void) {")
probe = probe.replace("    vk_hdr_off();   // the present checks read 8-bit swapchain pixels",
"""    if (cfg_int("NX2NAVI_PROBE_REQUIRED_FALLBACKS")) {
        vk_hdr_off();
        const GfxBackend *b = &gfx_vulkan_backend;
        uint64_t heap = 0;
        CHECK(mem_set_heap_size(16ull << 20, &heap) == 0 && heap, "SetHeapSize 16 MiB");
        int failed = test_required_fallbacks(b, (uint8_t *)(uintptr_t)heap);
        b->finish();
        vk_pipeline_stop_preparation();
        vk_exec_draw_mfb_stop();
        vk_sync_shutdown();
        if (!vk_device_is_lost()) {
            vk_pipeline_shutdown();
            vk_exec_draw_shutdown();
            vk_exec_xfer_shutdown();
        }
        vk_backend_shutdown();
        return failed || vk_validation_errors_total() != 0;
    }
    vk_hdr_off();   // the present checks read 8-bit swapchain pixels""")
assert "NX2NAVI_PROBE_REQUIRED_FALLBACKS" in probe
walker = (source_root / "runtime/vk_exec.c").read_text()
anchor = """    return prepare_dispatch_inputs(ex, h, dispatch, input, attempted);
}"""
assert walker.count(anchor) == 1
walker = walker.replace(anchor, """    VkResult standins = vk_exec_draw_storage_standins_prepare(ex, dispatch->info, 1);
    if (standins != VK_SUCCESS) {
        vk_exec_dispatch_cancel(dispatch);
        if (vk_sync_stopping() || vk_device_is_lost()) return VK_EXEC_DISPATCH_STOPPED;
        vk_exec_required_graphics_unavailable(ex, h->op, "selected compute storage stand-ins unavailable");
        return VK_EXEC_DISPATCH_STOPPED;
    }
    return prepare_dispatch_inputs(ex, h, dispatch, input, attempted);
}""")
header = (source_root / "runtime/vk_exec.h").read_text()
mark = "void vk_exec_draw_fixed_shutdown(void);"
assert header.count(mark) == 1
header = header.replace(mark,
    "VkResult vk_exec_draw_storage_standins_prepare(VkExec *, const VkPipeInfo *, int allow_ordered);\n"
    "void vk_exec_draw_fallback_shutdown(void);\n" + mark)
backend = (source_root / "runtime/vk_backend.c").read_text()
mark = "    vk_exec_draw_fixed_shutdown();"
assert backend.count(mark) == 1
backend = backend.replace(mark, "    vk_exec_draw_fallback_shutdown();\n" + mark)

variants = {"vk_exec_draw.c": draft, "vk_exec_probe.c": probe, "vk_exec.c": walker,
    "vk_exec.h": header, "vk_backend.c": backend, "fallback_probe_spv.h": (out / "fallback_probe_spv.h").read_text()}
vfs = out / "witness-inputs"
vfs.mkdir(exist_ok=True)
for name, data in variants.items():
    (vfs / name).write_bytes(data.encode())
(out / "witness-vfs.json").write_text(json.dumps({"version": 0, "case-sensitive": False, "use-external-names": False,
    "roots": [{"type": "file", "name": (root / "runtime" / name).as_posix(),
               "external-contents": (vfs / name).as_posix()} for name in variants]}, indent=2))
