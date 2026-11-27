"""Compose the ordinary retained presentation packet over an exact staged runtime."""

from hashlib import sha256
import argparse
import json
from pathlib import Path

STAGE = Path(__file__).resolve().parent
PACKET = STAGE / "packet"


def once(text, before, after):
    n = text.count(before)
    if n != 1:
        raise ValueError(f"Expected one presentation anchor, got {n}: {before[:110]}")
    return text.replace(before, after, 1)


def included(text, name):
    return once(text, '#include "vk.h"', f'#include "vk.h"\n#include "{name}"')


def backend(text):
    text = included(text, "vk_present_source.h")
    text = once(text, "typedef struct { VkImage image; VkFormat format;",
                "typedef struct { VkTexturePresentSource *source; VkImage image; VkFormat format;")
    text = once(text, "        PresentJob j = job;", "        PresentJob j = job;\n        job = (PresentJob){0};")
    text = once(text, "        vk_present_blit(j.image, VK_IMAGE_LAYOUT_GENERAL, j.format, j.w, j.h, j.has_crop ? j.crop : NULL);",
        """        const VkPresentSourceDisposition handed = vk_present_blit_owned(j.image, VK_IMAGE_LAYOUT_GENERAL,
            j.format, j.w, j.h, j.has_crop ? j.crop : NULL, j.frame, &j.source);
        if (handed == VK_PRESENT_SOURCE_UNSENT) vk_texture_present_release(j.source);
        else if (j.source) rt_fatal("vk: the composition slot lost its source transfer");""")
    text = once(text, """    const VkTexImage *img = vk_texture_get(t);
    int held = frame_hold(vk_exec_pending_draws_take(), vk_dlaa_resized_take(), frame);
    if (held || !img || !(img->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {""",
        """    const int held = frame_hold(vk_exec_pending_draws_take(), vk_dlaa_resized_take(), frame);
    VkTexImage selected = {0};
    VkTexturePresentSource *source = NULL;
    if (held) (void)vk_texture_get(t);
    else source = vk_texture_present_capture(t, frame, &selected);
    if (held || !selected.image || !(selected.aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {""")
    text = once(text, """    PresentJob j = {.image = img->image, .format = img->format, .w = (int)img->width, .h = (int)img->height, .frame = frame,
                    .at = at_ns, .queued = queued, .value = value};
    vk_hdr_present_source(img, &j.image, &j.format);   // NX2NAVI_HDR: the float picture the game copied into it, same size""",
        """    PresentJob j = {.source = source, .image = selected.image, .format = selected.format,
        .w = (int)selected.width, .h = (int)selected.height, .frame = frame, .at = at_ns, .queued = queued, .value = value};""")
    text = once(text, "    const tex_t *tex;   // RI_RELEASE: a copy the item owns (the game may reuse the object's memory)",
                "    const tex_t *tex;   // RI_RELEASE/RI_PRESENT own a copy of the original guest descriptor")
    text = once(text, "            present_image(it.tex, it.has_crop ? it.crop : NULL, it.at, it.queued, frame, it.value);",
                "            present_image(it.tex, it.has_crop ? it.crop : NULL, it.at, it.queued, frame, it.value);\n"
                "            free((void *)it.tex);")
    text = once(text, "    ReplayItem it = {.kind = RI_PRESENT, .tex = t, .at = at_ns, .queued = kern_now_ns()};",
        """    tex_t *copy = t ? malloc(sizeof *copy) : NULL;
    if (t && !copy) rt_fatal("vk: retaining the queued present descriptor");
    if (copy) *copy = *t;
    ReplayItem it = {.kind = RI_PRESENT, .tex = copy, .at = at_ns, .queued = kern_now_ns()};""")
    text = once(text, "    vk_sync_shutdown();\n    vk_mem_shutdown();",
                "    vk_sync_shutdown();\n    vk_present_sources_finish();\n    vk_mem_shutdown();")
    text = once(text, "    present_image(PH.t, PH.has_crop",
                "    present_image(PH.has_texture ? &PH.texture : NULL, PH.has_crop")
    text = once(text, "                PH.on = 1, PH.t = t, PH.has_crop = crop != NULL, PH.at_ns = at_ns, PH.queued = queued, PH.frame = frame;",
        """                PH.on = 1, PH.has_texture = t != NULL, PH.has_crop = crop != NULL;
                if (t) PH.texture = *t;
                PH.at_ns = at_ns, PH.queued = queued, PH.frame = frame;""")
    return once(text, "    const tex_t *t;\n    int crop[4], has_crop;", "    tex_t texture;\n    int crop[4], has_crop, has_texture;")


def texture(text):
    text = included(text, "vk_present_source.h")
    text = once(text, "static void gpu_output_replaced(const Tex *, VkImage old, VkImage next);",
        "static void gpu_output_replaced(const Tex *, VkImage old, VkImage next);\n"
        "static void present_writer_texture_replaced(uint64_t serial, VkImage image);")
    text = once(text, "if (e->pub.image != next) gpu_output_replaced(e, e->pub.image, next);",
        "if (e->pub.image != next) {\n"
        "        present_writer_texture_replaced(e->t.serial, e->pub.image);\n"
        "        gpu_output_replaced(e, e->pub.image, next);\n"
        "    }")
    text = once(text, "static void destroy_tex(Tex *e) {\n    gpu_output_replaced",
        "static void destroy_tex(Tex *e) {\n    present_writer_texture_replaced(e->t.serial, e->pub.image);\n    gpu_output_replaced")
    text = once(text,
        "            if ((native_custody_shape(q) || native_output_shape(q)) && vk_native_image_busy(q->pub.image)) continue;",
        "            if (vk_native_image_busy(q->pub.image)) continue;")
    original = """const VkTexImage *vk_texture_get(const tex_t *t) {
    if (!t || !t->mem) return NULL;
    lock();
    Tex *e = entry_of(t);
    if (e) make_fresh(e);
    if (tex_deferred) e = NULL;
    unlock();
    return e ? &e->pub : NULL;
}"""
    return once(text, original, """static Tex *texture_get_locked(const tex_t *t) {
    Tex *e = entry_of(t);
    if (e) make_fresh(e);
    return tex_deferred ? NULL : e;
}

const VkTexImage *vk_texture_get(const tex_t *t) {
    if (!t || !t->mem) return NULL;
    lock();
    Tex *e = texture_get_locked(t);
    unlock();
    return e ? &e->pub : NULL;
}

#include "vk_present_source_texture.inc" """.rstrip())


def memory(text):
    endpoint = "VkNativeImageHold *vk_native_image_acquire(VkImage image) {"
    return once(text, endpoint, """VkNativeImageHold *vk_native_image_acquire_owned(VkImage image) {
    native_image_lock();
    VkNativeImageHold *hold = native_image_register(image);
    if (hold->uses == UINT_MAX) rt_fatal("vk: native image use count exhausted");
    hold->uses++;
    plat_rmutex_unlock(&cmd_lock);
    return hold;
}

""" + endpoint)


def accounting(text):
    text = included(text, "vk_present_alloc.h")
    for original, admitted in (("vmaCreateImage(", "present_allocate_image("),
                               ("vmaCreateBuffer(", "present_allocate_buffer("),
                               ("vmaDestroyImage(", "resource_core_vma_destroy_image("),
                               ("vmaDestroyBuffer(", "resource_core_vma_destroy_buffer(")):
        text = text.replace(original, admitted)
    return text


def display(text):
    text = included(text, "vk_present_source.h")
    anchor = "static int flip_locked(void) {"
    text = once(text, anchor, '#include "vk_present_source_wsi.inc"\n\n' + anchor)
    text = once(text, "    if (!g_flip_on) return 0;\n    g_flip_on = 0;",
        """    if (!g_flip_on) return 0;
    const PresentSourceFlip picture = g_source_flip;
    g_source_flip = (PresentSourceFlip){0};
    g_flip_on = 0;""")
    anchor = '    vk_device_lost_check(r, "the present");'
    text = once(text, anchor, anchor + """
    if (picture.source.id && picture.destination == g_sc_img[g_flip_idx] &&
        picture.index == g_flip_idx && picture.generation == g_source_generation && vk_texture_present_trace(picture.frame)) {
        const char *fate = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR ? "accepted" : "unshown";
        rt_log("resource-core present-source %s frame=%llu generation=%llu source=%llu owner=%llu "
               "src=%p dst=%p swapchain_index=%u output_width=%u output_height=%u result=%d",
               fate, (unsigned long long)picture.frame, (unsigned long long)picture.generation,
               (unsigned long long)picture.source.id, (unsigned long long)picture.source.native_owner,
               (void *)picture.source.image, (void *)picture.destination, picture.index,
               picture.width, picture.height, (int)r);
    }""")
    text = once(text, "    g_sc = made;\n    g_sc_fmt = sf.format;",
        """    g_sc = made;
    if (++g_source_generation == 0) rt_fatal("gfx: retained presentation swapchain generation exhausted");
    g_sc_fmt = sf.format;""")
    before = "static void present_image(VkImage src, VkImageLayout layout, VkFormat fmt, int w, int h, const int crop[4], int defer) {"
    text = once(text, before, """static VkPresentSourceDisposition present_image(VkImage src, VkImageLayout layout, VkFormat fmt,
    int w, int h, const int crop[4], int defer, uint64_t frame, VkTexturePresentSource **owner) {
    const VkPresentSourceInfo input = vk_texture_present_source_info(owner ? *owner : NULL);
    if (input.id && (src != input.image || fmt != input.format || w != (int)input.width || h != (int)input.height))
        rt_fatal("gfx: the composition input differs from the retained presentation source");
    VkPresentSourceDisposition fate = VK_PRESENT_SOURCE_UNSENT;
    PresentSourceUse completed = {0};""")
    text = once(text, "    if (vk_device_is_lost()) return;   // the run is ending (vk_device.c vk_device_lost_check): nothing touches the device",
        """    if (vk_device_is_lost()) return fate;""")
    text = once(text, """        rt_log("gfx: present fence wait timed out");
        goto out;
    }
    const int separate = present_split();""",
        """        rt_log("gfx: present fence wait timed out");
        goto out;
    }
    completed = g_present_sources[slot];
    g_present_sources[slot] = (PresentSourceUse){0};
    const int separate = present_split();""")
    return display_submit(text)


def display_submit(text):
    anchor = "    r = vkQueueSubmit2(c->gfx_queue, 1, &si, g_fence[slot]);\n    vk_queue_unlock();"
    text = once(text, anchor, """    const uint64_t handed = vk_sync_handed_final_fence();
    if (input.id && handed < input.recorded_through)
        rt_fatal("gfx: the present read preceded its recorded producer prefix");
    r = vkQueueSubmit2(c->gfx_queue, 1, &si, g_fence[slot]);
    vk_queue_unlock();
    if (input.id && (r == VK_SUCCESS || !present_source_known_unsent(r))) {
        g_present_sources[slot] = (PresentSourceUse){*owner, frame, g_source_generation, handed};
        *owner = NULL;
        fate = r == VK_SUCCESS ? VK_PRESENT_SOURCE_SUBMITTED : VK_PRESENT_SOURCE_UNCERTAIN;
        present_source_report(r == VK_SUCCESS ? "submitted" : "uncertain", frame, g_source_generation, input, handed);
        if (r == VK_SUCCESS && !via_ng && !split && !vk_fg_active() && !vk_dlssg_active() && dst == g_sc_img[idx]) {
            g_source_flip = (PresentSourceFlip){.source = input, .destination = dst, .frame = frame,
                .generation = g_source_generation, .handed = handed, .index = idx,
                .width = g_sc_ext.width, .height = g_sc_ext.height};
        }
    }""")
    anchor = '        vk_device_lost_check(r, "the present\'s submit");'
    text = once(text, anchor, anchor + """
        if (fate == VK_PRESENT_SOURCE_UNCERTAIN)
            rt_fatal("gfx: the present source submission could not be proven (%d)", (int)r);""")
    anchor = """    g_frame++;
    if (cap) {
        vkWaitForFences(c->device, 1, &g_fence[slot], VK_TRUE, 5000000000ull);"""
    text = once(text, anchor, """    g_frame++;
    if (cap && r == VK_SUCCESS && vkWaitForFences(c->device, 1, &g_fence[slot], VK_TRUE, 5000000000ull) == VK_SUCCESS) {""")
    anchor = """out:
    plat_rmutex_unlock(&g_pl);
}

void vk_present_image"""
    text = once(text, anchor, """out:
    if (fate == VK_PRESENT_SOURCE_UNSENT)
        present_source_report("canceled", frame, g_source_generation, input, vk_sync_handed_final_fence());
    plat_rmutex_unlock(&g_pl);
    present_source_complete(&completed);
    return fate;
}

void vk_present_image""")
    text = once(text, "    present_image(src, layout, fmt, w, h, crop, 0);",
                "    (void)present_image(src, layout, fmt, w, h, crop, 0, 0, NULL);")
    text = once(text, "    present_image(src, layout, fmt, w, h, crop, 1);",
                "    (void)present_image(src, layout, fmt, w, h, crop, 1, 0, NULL);")
    anchor = "// The boot screen on a black frame (menu_boot_frame)"
    text = once(text, anchor, """VkPresentSourceDisposition vk_present_blit_owned(VkImage image, VkImageLayout layout, VkFormat format,
    int width, int height, const int crop[4], uint64_t frame, VkTexturePresentSource **source) {
    return present_image(image, layout, format, width, height, crop, 1, frame, source);
}

""" + anchor)
    text = once(text, "1920, 1080, NULL, 0); }", "1920, 1080, NULL, 0, 0, NULL); }")
    return accounting(text)


def window_api(text):
    text = once(text, '#include "nvn_api.h"', '''#include "nvn_api.h"
#include "vk.h"
#include "vk_present_source.h"''')
    anchor = "    memcpy(o->tex, s->tex, sizeof o->tex);"
    return once(text, anchor, anchor + """
    if (vk_present_observe_on())
        for (int i = 0; i < o->ntex; ++i) vk_present_window_observe((const tex_t *)o->tex[i]);
""")


def texture_batches(text):
    previous = "if (vk_gpu_output_observer_on()) gpu_output_batch_transition"
    if text.count(previous) != 5:
        raise ValueError("The actual recording-part disposition hooks changed")
    return text.replace(previous, "if (vk_gpu_output_observer_on() || vk_present_observe_initialized()) gpu_output_batch_transition")


def replay(text):
    text = included(text, "vk_present_source.h")
    anchor = "void vk_exec_targets_written(VkExec *ex) {"
    text = once(text, anchor, """static void present_target_write(VkExec *ex, const VkExecTarget *target, VkRect2D rect,
                                 unsigned kind, unsigned whole, unsigned load, unsigned store) {
    if (!vk_present_observe_on() || !target->tex || !target->image || target->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    const VkPresentWriter writer = {.image = target->image, .scene = at.scene, .ordinal = at.ordinal,
        .fence = ex->fence, .program = kind == PRESENT_WRITER_DRAW && ex->prog ? ex->prog->serial : 0,
        .rect = rect, .kind = kind, .level = target->level, .layer = target->base_layer, .layers = target->layers,
        .whole = whole, .load = load, .store = store};
    vk_present_writer_observe(target->tex, &writer);
}

""" + anchor)
    anchor = "        const VkExecTargetBinding *t = &ex->target_bindings[slot];"
    text = once(text, anchor, anchor + """
        if (slot < 8 && vk_present_observe_on())
            present_target_write(ex, &ex->color[slot], vk_exec_scissor(ex), PRESENT_WRITER_DRAW, 0,
                                 VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE);
""")
    anchor = "    vkCmdClearAttachments(ex->cb, 1, a, 1, &cr);"
    text = once(text, anchor, anchor + """
    if ((a->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) && a->colorAttachment < 8 && vk_present_observe_on()) {
        const VkExecTarget *target = &ex->color[a->colorAttachment];
        unsigned whole = !cr.rect.offset.x && !cr.rect.offset.y && cr.rect.extent.width == target->width &&
                         cr.rect.extent.height == target->height && cr.layerCount == target->layers;
        present_target_write(ex, target, cr.rect, PRESENT_WRITER_CLEAR, whole,
                             VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE);
    }
""")
    anchor = "        vkCmdClearColorImage(ex->cb, t->image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);"
    return once(text, anchor, anchor + """
        present_target_write(ex, t, (VkRect2D){{0, 0}, {t->width, t->height}},
                             PRESENT_WRITER_CLEAR, 1, 0, 0);
""")


def transfers(text):
    text = included(text, "vk_present_source.h")
    anchor = "static void gpu_output_copy_destination(const Sub *s, unsigned full) {"
    text = once(text, anchor, """static void present_transfer_write(VkExec *ex, const tex_t *texture, const Sub *target,
                                   VkImage source, unsigned kind) {
    if (!vk_present_observe_on() || target->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return;
    const VkTexImage *image = target->img;
    const RcRegistryPosition at = vk_exec_resource_position();
    const unsigned whole = !target->x && !target->y && !target->z && !target->level && !target->layer0 &&
                           target->nz == 1 && target->w == image->width && target->h == image->height;
    const VkPresentWriter writer = {.image = image->image, .source_image = source,
        .scene = at.scene, .ordinal = at.ordinal, .fence = ex->fence,
        .rect = {{target->x, target->y}, {target->w, target->h}}, .kind = kind,
        .level = target->level, .layer = target->layer0, .layers = target->nz, .whole = whole};
    vk_present_writer_observe(texture, &writer);
}

""" + anchor)
    anchor = "        native_copy_destination(ex, &s, VK_NATIVE_INIT_BUFFER_COPY);"
    text = once(text, anchor, anchor + """
        present_transfer_write(ex, p->tex, &s, VK_NULL_HANDLE, PRESENT_WRITER_BUFFER_COPY);
""")
    anchor = "    native_copy_destination(ex, &d, VK_NATIVE_INIT_IMAGE_COPY);"
    text = once(text, anchor, anchor + """
    present_transfer_write(ex, p->dst, &d, s.img->image, PRESENT_WRITER_IMAGE_COPY);
""")
    anchor = "        vkCmdClearColorImage(ex->cb, img->image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rng);"
    return once(text, anchor, anchor + """
        present_transfer_write(ex, t, &s, VK_NULL_HANDLE, PRESENT_WRITER_CLEAR);
""")


def compose(baseline, out):
    units = {"vk_backend.c": backend, "vk_texture.c": texture, "vk_native_custody_memory.inc": memory,
             "gfx_present.c": display, "vk_color.c": accounting, "vk_fsr.c": accounting,
             "nvn_api_obj.c": window_api, "vk_exec.c": replay, "vk_exec_xfer.c": transfers,
             "vk_texture_uses.h": texture_batches}
    files = {}
    inputs = {}
    for name, transform in units.items():
        path = baseline / name
        raw = path.read_bytes()
        inputs[f"runtime/{name}"] = sha256(raw).hexdigest()
        files[f"runtime/{name}"] = transform(raw.decode("utf-8").replace("\r\n", "\n")).encode("utf-8")
    for path in sorted(PACKET.iterdir()):
        files[f"runtime/{path.name}"] = path.read_bytes()
    for name, data in files.items():
        path = out / "lane" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    (out / "lane.json").write_text(json.dumps({"files": sorted(files), "layout_changes": False}, indent=2) + "\n", encoding="utf-8")
    pins = {"input_sha256": inputs, "output_sha256": {name: sha256(raw).hexdigest() for name, raw in files.items()}}
    (out / "composed.json").write_text(json.dumps(pins, indent=2) + "\n", encoding="utf-8")
    print(f"Composed {len(files)} retained-presentation sources in {out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path, help="effective runtime directory of the chosen verified checkpoint")
    parser.add_argument("--out", type=Path, default=STAGE)
    args = parser.parse_args()
    compose(args.baseline, args.out)
