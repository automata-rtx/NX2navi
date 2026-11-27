"""Add actual bound native plane seeds/uses on top of the shared placement lifetime."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
import runpy
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
BASE = runpy.run_path(str(HERE / "compose_placement.py"))
one = BASE["one"]


def fragment(name):
    return (HERE / name).read_text(encoding="utf-8-sig").rstrip() + "\n\n"


def registry(source):
    anchor = "typedef struct {\n    RcRegistryPosition output, read;\n    RcRegistryImageBinding binding;\n} NativeImageRead;"
    return one(source, anchor, """int rc_registry_placed_image_written(RcRegistry *r, RcRegistryImageBinding binding, RcInterval placement,
    RcRegistryPosition output, int full_initialization) {
    if (!r || !binding.image || !binding.hold.id || !rc_registry_position_valid(output) || !(output.ordinal & 1)) return 0;
    lock_registry(r);
    Writer *owner = writer_of(r, binding.hold);
    const int exact = !r->stats.fail_closed && read_position_open(r, output) &&
        native_image_hold_exact(r, owner, binding.hold, binding.image, &placement) && !owner->native_projected &&
        (full_initialization || (!owner->native_conflict && !owner->native_unordered));
    if (exact) {
        if (full_initialization) {
            owner->native_conflict = 0;
            owner->native_unordered = 0;
        }
        if (rc_registry_position_compare(owner->native_output, output) < 0) {
            native_image_output_clear(r, owner);
            NativeImageOutput written = {output, binding.image};
            authority_overlaps(r, placement.range, native_image_conflict, &written);
            owner->native_output = output;
            r->native_image_outputs++;
        }
    }
    const int published = exact && !rc_registry_position_compare(owner->native_output, output);
    unlock_registry(r);
    return published;
}

""" + anchor)


def registry_header(source):
    anchor = "int rc_registry_native_image_read_current(RcRegistry *, uint64_t image, const RcInterval *,"
    return one(source, anchor, """// Actual operand bytes in the device allocation are opaque. Track its alias footprint and original write cut.
int rc_registry_placed_image_written(RcRegistry *, RcRegistryImageBinding, RcInterval placement,
                                      RcRegistryPosition output, int full_initialization);
""" + anchor)


def plane_header(source):
    anchor = "int vk_native_plane_copy_issued(const VkImagePlaneWrite *);"
    return one(source, anchor, anchor + """
int vk_native_placed_plane_prepare(VkNativeImageHold *, const tex_t *, const VkTexImage *, VkImagePlane *);
int vk_native_placed_seed(const VkImagePlaneWrite *);
void vk_native_placed_unknown_write(VkImage);
int vk_native_placed_overlap(VkImage, VkImage);
""")


def plane(source):
    anchor = "static int native_plane_record_write(const VkImagePlaneWrite *write, int project) {"
    source = one(source, anchor, fragment("placed_plane.inc") + anchor)
    anchor = """    VkNativeImageHold *hold = write->native;
    native_image_lock();
    const VkImagePlane *p = &hold->plane;"""
    source = one(source, anchor, """    VkNativeImageHold *hold = write->native;
    native_image_lock();
    if (hold->pool_placement) {
        const int valid = hold->plane.owner.id == write->plane.owner.id &&
            hold->plane.birth == write->plane.birth && placed_plane_write_locked(hold, write->output,
                (RcRegistryNativeRecording){write->batch, vk_exec_recording_command()}, !write->preserves, 1);
        plat_rmutex_unlock(&cmd_lock);
        return valid;
    }
    const VkImagePlane *p = &hold->plane;""")
    anchor = "    if (!hold || !chosen || chosen->bound || chosen->mirrored || chosen->gone) return 0;"
    source = one(source, anchor, "    if (!hold || !chosen || chosen->mirrored || chosen->gone) return 0;")
    anchor = "        p->birth == hold->fact.generation && p->topology == vk_native_effect_topology() &&"
    source = one(source, anchor, """        p->birth == hold->fact.generation &&
        (hold->pool_placement ? p->recipe.bound && chosen->bound : !chosen->bound && p->topology == vk_native_effect_topology()) &&""")
    anchor = "        rc_registry_native_attachment_read(rc_registry_runtime(), plane_binding(hold), p->birth, at, recording, version);"
    source = one(source, anchor, """        (hold->pool_placement ? placed_plane_predecessor_locked(hold, at, recording, version) :
            rc_registry_native_attachment_read(rc_registry_runtime(), plane_binding(hold), p->birth, at, recording, version));""")
    source = one(source, 'backing=%llu frame=%llu domain=native-only",', 'backing=%llu frame=%llu domain=%s",')
    anchor = """           (void *)view, selected->recipe.format, (unsigned)selected->recipe.aspect, (unsigned)layout,
           (unsigned long long)selected->interval.mapping, (unsigned long long)selected->interval.range.backing,
           (unsigned long long)frame);"""
    source = one(source, anchor, anchor.replace("(unsigned long long)frame);",
        '(unsigned long long)frame, selected->recipe.bound ? "pool-native" : "native-only");'))
    anchor = """        if (hold->plane.topology != vk_native_effect_topology() || !recording.part)
            rc_registry_native_attachment_discard(rc_registry_runtime(), plane_binding(hold));"""
    return one(source, anchor, """        if (hold->pool_placement) {
            if (!recording.part || !vk_native_effect_plane_check(hold->plane.interval, output) ||
                !placed_plane_write_locked(hold, output, recording, 0, 1)) {
                if (recording.part) placed_unknown_write_locked(hold);
                else rc_registry_native_attachment_discard(rc_registry_runtime(), plane_binding(hold));
            }
        } else if (hold->plane.topology != vk_native_effect_topology() || !recording.part)
            rc_registry_native_attachment_discard(rc_registry_runtime(), plane_binding(hold));""")


def xfer(source):
    source = one(source, "    if (s->img->bound || d->img->bound || s->img->mirrored || d->img->mirrored ||",
        "    if (s->img->mirrored || d->img->mirrored ||")
    source = one(source, '           projected ? "mapped" : "native-only", world,',
        '           source->image->bound || d->img->bound ? "pool-native" : projected ? "mapped" : "native-only", world,')
    source = one(source, '        if (!decline) {\n            retained = transfer_source(&s, p, ex->fence);',
        '        if (!decline && s.img->bound && d.img->bound && vk_native_placed_overlap(s.img->image, d.img->image))\n'
        '            decline = "physical-alias";\n'
        '        if (!decline) {\n            retained = transfer_source(&s, p, ex->fence);')
    for anchor, statement in (
        ("        vk_native_plane_attachment_discard(s.img->image);", "        if (s.img->bound) vk_native_placed_unknown_write(s.img->image);"),
        ("        vk_native_plane_attachment_discard(d.img->image);", "        if (d.img->bound) vk_native_placed_unknown_write(d.img->image);"),
        ("        vk_native_plane_attachment_discard(img->image);", "        if (img->bound) vk_native_placed_unknown_write(img->image);")
    ):
        source = one(source, anchor, statement + "\n" + anchor)
    return source


def texture(source):
    source = one(source, "static void init_image(Tex *e, VkCommandBuffer cb) {",
        """static int texture_placed_inline_clear_locked(Tex *);
static void init_image(Tex *e, VkCommandBuffer cb) {""")
    a = source.index("static void init_image(")
    b = source.index("\n}\n", a)
    body = source[a:b]
    body += """
    if (e->pub.bound && !((e->f.depth || e->f.stencil) &&
         (uint64_t)(uintptr_t)cb == vk_exec_recording_command() && texture_placed_inline_clear_locked(e)))
        vk_native_placed_unknown_write(e->pub.image);"""
    source = source[:a] + body + source[b:]
    anchor = "    vkCmdCopyBufferToImage(cb, buf, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, n, rg);"
    source = one(source, anchor, anchor + "\n    if (e->pub.bound) vk_native_placed_unknown_write(e->pub.image);")
    anchor = "        if (checked > 0) vk_native_plane_attachment_discard(e->pub.image);"
    source = one(source, anchor, """        if (checked > 0 && e->pub.bound) vk_native_placed_unknown_write(e->pub.image);
""" + anchor)
    anchor = "\n        vk_native_plane_attachment_discard(e->pub.image);\n        if (native_output_shape(e))"
    source = one(source, anchor, "\n        if (e->pub.bound) vk_native_placed_unknown_write(e->pub.image);" + anchor)
    anchor = """    vk_native_plane_attachment_discard(image);
    vk_texture_attachment_storage_written(image, addr);"""
    return one(source, anchor, """    vk_native_placed_unknown_write(image);
    vk_native_plane_attachment_discard(image);
    vk_texture_attachment_storage_written(image, addr);""")


def uses(source):
    anchor = "int vk_texture_plane_preserve_prepare(const tex_t *texture, const VkTexImage *image, VkImageSubresourceRange range,"
    source = one(source, anchor, fragment("placed_prepare.inc") + anchor)
    anchor = """    VkNativeMapping mapped;
    VkImagePlane plane;
    lock();
    uint64_t batch = 0;"""
    source = one(source, anchor, """    if (image->bound) {
        lock();
        const int retained = texture_placed_prepare_locked(texture, image, fence, 0, 1, out);
        unlock();
        return retained;
    }
""" + anchor)
    anchor = """    lock();
    uint64_t batch = 0;
    VkNativeImageHold *hold = texture_native_use(texture, image->image, &batch, 1, NULL);
    VkNativeImageFact actual;"""
    source = one(source, anchor, """    if (image->bound) {
        lock();
        const int retained = texture_placed_prepare_locked(texture, image, fence, 1, 1, out);
        unlock();
        return retained;
    }
""" + anchor)
    anchor = """    *projected = source_projected && (whole ?"""
    source = one(source, anchor, """    if (image->bound) {
        *projected = 0;
        lock();
        const int retained = texture_placed_prepare_locked(texture, image, fence, whole, 1, out);
        unlock();
        return retained;
    }
""" + anchor)
    anchor = """    vk_native_plane_watch_seed(write, opcode);
    if (rt_knob("NATIVE_CUSTODY_LOG", "0")) {"""
    return one(source, anchor, """    if (write->plane.recipe.bound) return 1;
""" + anchor)


def exec_source(source):
    anchor = """        if (actual_writes & (1u << slot))
            vk_texture_attachment_written((VkImage)(uintptr_t)t->binding.image, ex->fence,
                                          !!(ex->native_attachment_mask & (1u << slot)));"""
    source = one(source, anchor, """        if (actual_writes & (1u << slot)) {
            const VkExecTarget *target = slot < 8 ? &ex->color[slot] : &ex->depth;
            const int retained = !!(ex->native_attachment_mask & (1u << slot));
            if (!retained && target->img && target->img->bound)
                vk_native_placed_unknown_write((VkImage)(uintptr_t)t->binding.image);
            vk_texture_attachment_written((VkImage)(uintptr_t)t->binding.image, ex->fence, retained);
        }""")
    anchor = """    vk_texture_attachment_written(target->image, ex->fence, !!(ex->native_attachment_mask & bit));
    if (!vk_texture_plane_issued(&retained, bit & 0x100 ? OP_CLEAR_DS : OP_CLEAR_COLOR))
        vk_native_plane_revoke(target->image);"""
    source = one(source, anchor, """    if (!target->img || !target->img->bound)
        vk_texture_attachment_written(target->image, ex->fence, !!(ex->native_attachment_mask & bit));
    if (!vk_texture_plane_issued(&retained, bit & 0x100 ? OP_CLEAR_DS : OP_CLEAR_COLOR)) {
        if (target->img && target->img->bound) vk_native_placed_unknown_write(target->image);
        vk_native_plane_revoke(target->image);
    }""")
    for opcode in ("OP_CLEAR_COLOR", "OP_CLEAR_DS"):
        marker = f"        if (!vk_texture_plane_issued(&retained, {opcode})) {{\n            vk_native_plane_attachment_discard(t->image);"
        source = one(source, marker, marker.replace("            vk_native_plane_attachment_discard",
            "            if (t->img && t->img->bound) vk_native_placed_unknown_write(t->image);\n"
            "            vk_native_plane_attachment_discard"))

    anchor = "    vkCmdBeginRendering(ex->cb, &ri);"
    source = one(source, anchor, """    VkImagePlaneWrite placed_clear[9] = {{0}};
    if (!tonemap) {
        for (unsigned i = 0; i <= 8; ++i) {
            if (i < 8 && (i >= ri.colorAttachmentCount || (i == 1 && ex->hud_alpha_attachment))) continue;
            const VkRenderingAttachmentInfo *attachment = i == 8 ? ri.pDepthAttachment : &ca[i];
            const VkExecTarget *target = i == 8 ? &ex->depth : &ex->color[i];
            const VkTexImage *img = target->img;
            if (!attachment || !img || !img->bound || !attachment_same_plane(target, img) ||
                attachment->loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR ||
                ri.renderArea.offset.x || ri.renderArea.offset.y ||
                ri.renderArea.extent.width != img->width || ri.renderArea.extent.height != img->height ||
                ri.layerCount != 1) continue;
            const VkImageSubresourceRange range = {target->aspect, 0, 1, 0, 1};
            vk_texture_plane_clear_prepare(target->tex, img, range, ex->fence, &placed_clear[i]);
        }
    }
""" + anchor)
    anchor = """    if (ri.pDepthAttachment && ri.pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
        copy_observe_depth_writer(ex, &ex->depth, "initial-pass-clear");"""
    return one(source, anchor, anchor + """
    if (!tonemap) for (unsigned i = 0; i <= 8; ++i) {
        if (i < 8 && (i >= ri.colorAttachmentCount || (i == 1 && ex->hud_alpha_attachment))) continue;
        const VkRenderingAttachmentInfo *attachment = i == 8 ? ri.pDepthAttachment : &ca[i];
        const VkExecTarget *target = i == 8 ? &ex->depth : &ex->color[i];
        if (!attachment || !target->img || !target->img->bound || attachment->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) continue;
        if (!vk_texture_plane_issued(&placed_clear[i], i == 8 ? OP_CLEAR_DS : OP_CLEAR_COLOR))
            vk_native_placed_unknown_write(target->image);
    }
""".rstrip())


def compose(parent, output):
    BASE["compose"](parent, output)
    manifest = json.loads((parent / "input-manifest.json").read_bytes())
    receipt = output / "composed.json"
    proof = json.loads(receipt.read_bytes())
    transforms = {"resource_core_registry.h": registry_header, "resource_core_registry.c": registry,
                  "vk_native_image_plane.h": plane_header, "vk_native_image_plane_memory.inc": plane,
                  "vk_texture_uses.h": uses, "vk_exec_xfer.c": xfer, "vk_texture.c": texture, "vk_exec.c": exec_source}
    with ZipFile(parent / "source-overlay.zip") as archive:
        for name, transform in transforms.items():
            key = "runtime/" + name
            path = output / "lane" / key
            if key in proof["output_sha256"]:
                raw = path.read_bytes()
                assert sha256(raw).hexdigest() == proof["output_sha256"][key]
            else:
                raw = archive.read(key) if key in manifest["source_overlay"] else (parent / "inputs" / key).read_bytes()
                proof["input_sha256"][key] = sha256(raw).hexdigest()
                assert proof["input_sha256"][key] == manifest["effective_source_inputs"][key]
            changed = transform(raw.decode().replace("\r\n", "\n")).encode()
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(changed)
            proof["output_sha256"][key] = sha256(changed).hexdigest()
    receipt.write_text(json.dumps(proof, indent=2)+"\n",encoding="utf-8")
    (output / "lane.json").write_text(json.dumps({"files":sorted(proof["output_sha256"]),"layout_changes":False},
                                                indent=2)+"\n",encoding="utf-8")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    compose(args.parent.resolve(strict=True), args.output)
