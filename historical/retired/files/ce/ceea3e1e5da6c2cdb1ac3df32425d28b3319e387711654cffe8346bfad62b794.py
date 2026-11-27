"""Add private save-free controls to the pinned presentation source graft."""

from hashlib import sha256
from pathlib import Path

HERE = Path(__file__).resolve().parent


def insert(text, anchor, before="", after=""):
    if text.count(anchor) != 1:
        raise ValueError(f"Focused presentation anchor changed: {anchor}")
    return text.replace(anchor, before + anchor + after, 1)


def compose(inputs, effective, archive):
    def original(name):
        key = "runtime/" + name
        if key not in inputs:
            data = (archive / key).read_bytes()
            if sha256(data).hexdigest() != effective[key]:
                raise ValueError(f"Wrong verified probe input: {key}")
            return data.decode("utf-8")
        return inputs[key].decode("utf-8")

    def write(name, text):
        inputs["runtime/" + name] = text.encode("utf-8")

    probe = insert(original("vk_exec_probe.c"), "int probe_vkexec(void) {",
                   before='#include "focused_present_probe.inc"\n\n')
    probe = insert(probe, "    uint64_t first = 0, last = 0;", before="""    if (getenv("NX2NAVI_PROBE_FOCUSED_PRESENT")) {
        int failed = focused_present_probe(b, guest);
        __atomic_store_n(&allowed, 3, __ATOMIC_RELEASE);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return failed || vk_validation_errors_total();
    }
""")
    write("vk_exec_probe.c", probe)
    inputs["runtime/focused_present_probe.inc"] = (HERE / "probe.inc").read_bytes()

    backend = insert(original("vk_backend.c"), "        const VkPresentSourceDisposition handed =",
                     before="""        extern void focused_present_job(uint64_t, const VkTexturePresentSource *);
        if (getenv("NX2NAVI_PROBE_FOCUSED_PRESENT")) focused_present_job(j.frame, j.source);
""")
    backend = insert(backend, "        int shown = vk_present_flip();",
                     after="""
        extern void focused_present_disposition(uint64_t, int);
        if (getenv("NX2NAVI_PROBE_FOCUSED_PRESENT")) focused_present_disposition(j.frame, shown);
""")
    write("vk_backend.c", backend)

    display = insert(original("gfx_present.c"),
                     "    if (wsys_minimized() || !g_sc) goto out;",
                     after="""
    extern int focused_present_unsent(void);
    if (input.id && getenv("NX2NAVI_PROBE_FOCUSED_PRESENT") && focused_present_unsent()) goto out;
""")
    display = insert(display, "    r = vkQueueSubmit2(c->gfx_queue, 1, &si, g_fence[slot]);",
                     before="""    extern void focused_present_graphics(void);
    if (input.id && getenv("NX2NAVI_PROBE_FOCUSED_PRESENT")) focused_present_graphics();
""")
    display = insert(display, '    vk_device_lost_check(r, "the present");',
                     after="""
    extern void focused_present_swapchain(uint64_t, uint64_t, VkPresentSourceInfo, VkResult);
    if (picture.source.id && getenv("NX2NAVI_PROBE_FOCUSED_PRESENT"))
        focused_present_swapchain(picture.frame, picture.generation, picture.source, r);
""")
    write("gfx_present.c", display)

    texture = original("vk_texture.c") + """
int focused_present_drop(const tex_t *t, VkImage wanted) {
    lock();
    Tex *e = entry_of(t);
    const int matched = e && e->pub.image == wanted && vk_native_image_busy(wanted);
    if (matched) drop_tex(e, DROP_OVERWRITTEN);
    unlock();
    return matched;
}
"""
    write("vk_texture.c", texture)
    memory = insert(original("vk_memory.c"), "    if (d->native) {\n        VkNativeRetiredView *view",
                    before="""    extern void focused_present_image_destroyed(VkImage);
    if (d->native && getenv("NX2NAVI_PROBE_FOCUSED_PRESENT"))
        focused_present_image_destroyed((VkImage)(uintptr_t)d->handle);
""")
    write("vk_memory.c", memory)

