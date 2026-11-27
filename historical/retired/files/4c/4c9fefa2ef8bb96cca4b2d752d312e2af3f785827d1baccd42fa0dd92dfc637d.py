"""Use exact resolved Vulkan image-copy operands and retain bounded rejection evidence."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
BASE = runpy.run_path(str(HERE.parent / "compose_copy.py"))


def one(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one resolved-copy hook: {old[:120]}")
    return source.replace(old, new, 1)


def fragment(name):
    return (HERE / name).read_text(encoding="utf-8-sig").rstrip() + "\n"


def xfer(source):
    a = source.index("static int transfer_plane_shape(")
    b = source.index("static NativeTransferSource transfer_source(", a)
    source = source[:a] + """static int transfer_view_format(const tex_t *original, const view_t *view, int authored,
                                VkFormat actual) {
    if (!authored || !view->set_format || view->format == original->d.format) return 1;
    TexVkFormat selected;
    return tex_vk_format(view->format, &selected) && selected.vk == actual &&
        selected.ideal == actual && !selected.expand_rgb && !selected.astc_bw;
}

static const char *transfer_selection_reason(const p_copy_t2t *p, const Sub *s, const Sub *d,
                                              const VkImageCopy *copy) {
""" + fragment("shape_check.inc") + "}\n\n" + source[b:]
    source = one(source, "vk_texture_plane_load(p->src, &p->sv, p->has_sv, VK_IMAGE_USAGE_TRANSFER_SRC_BIT,",
        """vk_texture_plane_load(p->src, NULL, 0, VK_IMAGE_USAGE_TRANSFER_SRC_BIT,""")
    a = source.index("static void transfer_plane_decline(")
    b = source.index("static void transfer_plane_receipt", a)
    source = source[:a] + """static void transfer_plane_decline(const char *reason, const p_copy_t2t *p,
                                   const Sub *s, const Sub *d, const VkImageCopy *copy) {
""" + fragment("diagnose.inc") + "}\n\n" + source[b:]
    a = source.index("    NativeTransferSource retained = {0};", source.index("static void copy_t2t("))
    b = source.index("    if (s.img->samples > 1", a)
    source = source[:a] + """    NativeTransferSource retained = {0};
    VkImagePlaneWrite output = {0};
    int projected = 0;
    const VkImageCopy cp = {sl, sub_offset(&s), dl, sub_offset(&d), sub_extent(&s)};
    if (same_size && same_format && s.img->samples == d.img->samples) {
        // The original descriptor spelling has already resolved into these native subresources.
        // This command binds an image and subresource, so it does not require a Vulkan image view.
        const char *decline = transfer_selection_reason(p, &s, &d, &cp);
        if (!decline) {
            retained = transfer_source(&s, p, ex->fence);
            if (retained.image) {
                const VkImageSubresourceLayers dst = cp.dstSubresource;
                const int whole = !cp.dstOffset.x && !cp.dstOffset.y && !cp.dstOffset.z &&
                    cp.extent.width == max1(d.img->width >> dst.mipLevel) &&
                    cp.extent.height == max1(d.img->height >> dst.mipLevel);
                const VkImageSubresourceRange range = {dst.aspectMask, dst.mipLevel, 1, dst.baseArrayLayer, dst.layerCount};
                if (!vk_texture_plane_copy_prepare(p->dst, d.img, range, &retained.plane, retained.projected,
                                                   whole, ex->fence, &output, &projected))
                    decline = "destination-unproved";
            } else decline = "source-unproved";
        }
        if (decline) transfer_plane_decline(decline, p, &s, &d, &cp);
    }
""" + source[b:]
    return one(source, "        VkImageCopy cp = {sl, sub_offset(&s), dl, sub_offset(&d), sub_extent(&s)};\n", "")


def header(source):
    anchor = "int vk_native_plane_copy_issued(const VkImagePlaneWrite *);"
    return one(source, anchor, anchor + """

typedef struct {
    VkDeviceMemory memory;
    VkDeviceSize offset, size;
    uint64_t birth, owner, plane_part;
    unsigned initialization;
    RcRegistryPosition initial_position, plane_output, last_effect;
    int plane_completed, physical_completed;
    RcRegistryPosition physical_seed, physical_output;
    uint64_t physical_version, physical_part;
    unsigned fate;
} VkTransferPlaneFact;
void vk_native_transfer_fact(VkImage, RcRegistryPosition, RcRegistryNativeRecording, VkTransferPlaneFact *);
void vk_texture_transfer_fact(VkImage, RcRegistryPosition, uint64_t fence, VkTransferPlaneFact *);""")


def memory(source):
    anchor = "static RcRegistryImageBinding plane_binding(const VkNativeImageHold *hold) {"
    return one(source, anchor, """void vk_native_transfer_fact(VkImage image, RcRegistryPosition read, RcRegistryNativeRecording recording,
                              VkTransferPlaneFact *out) {
    native_image_lock();
    const VkNativeImageHold *hold = *native_image_link(image);
    if (hold) {
        const VkNativeImageFact *f = &hold->fact;
        const VkImagePlane *plane = &hold->plane;
        *out = (VkTransferPlaneFact){.memory = f->placement.memory, .offset = f->placement.offset,
            .size = f->placement.size, .birth = f->generation, .owner = plane->owner.id,
            .initialization = f->init, .initial_position = f->init_position};
        if (rc_registry_position_compare(plane->output, read) < 0) {
            out->plane_output = plane->output;
            out->plane_part = plane->batch;
            out->plane_completed = plane->completed;
        }
        RcRegistryNativeAttachment version;
        const RcRegistryImageBinding binding = {(uint64_t)(uintptr_t)image, plane->owner};
        if (plane->owner.id && rc_registry_native_attachment_read(rc_registry_runtime(), binding,
                plane->birth, read, recording, &version)) {
            out->physical_seed = version.initialized;
            out->physical_output = version.output;
            out->physical_version = version.version;
            out->physical_part = version.recording.part;
            out->physical_completed = version.completed;
        }
        if (rc_registry_position_compare(f->last_effect, read) < 0) out->last_effect = f->last_effect;
    }
    plat_rmutex_unlock(&cmd_lock);
}

""" + anchor)


def uses(source):
    anchor = "static int texture_plane_view_supported(const TexSlot *slot) {"
    return one(source, anchor, """void vk_texture_transfer_fact(VkImage image, RcRegistryPosition at, uint64_t fence,
                               VkTransferPlaneFact *out) {
    lock();
    const RcRegistryNativeRecording recording = texture_plane_active_recording(fence);
    vk_native_transfer_fact(image, at, recording, out);
    const uint64_t part = out->physical_version ? out->physical_part : out->plane_part;
    if (part) {
        if (out->physical_version ? out->physical_completed : out->plane_completed) out->fate = 4;
        else if (part == recording.part) out->fate = 1;
        else for (const TextureUseBatch *batch = texture_uses.sealed_head; batch; batch = batch->next)
            if (batch->id == part) {
                const uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
                out->fate = state == TEXTURE_BATCH_HANDED ? 3 : state == TEXTURE_BATCH_ABANDONED ? 5 : 2;
                break;
            }
    }
    unlock();
}

""" + anchor)


def exec_source(source):
    anchor = "void vk_exec_targets_written(VkExec *ex, uint32_t native_mask, uint32_t actual_writes) {"
    source = one(source, anchor, """static void copy_observe_depth_writer(VkExec *ex, const VkExecTarget *target, const char *kind) {
    if (!target->image || !target->tex || !target->img || target->format != VK_FORMAT_D32_SFLOAT) return;
    static int knob;
    int active = __atomic_load_n(&knob, __ATOMIC_RELAXED);
    if (!active) {
        active = rt_knob("NATIVE_TRANSFER_TRACE", "0") ? 2 : 1;
        __atomic_store_n(&knob, active, __ATOMIC_RELAXED);
    }
    if (active != 2 || frame_step_world_us() < 0) return;
    static uintptr_t seen[12];
    const uintptr_t identity = (uintptr_t)target->image;
    for (unsigned i = 0; i < sizeof seen / sizeof seen[0]; ++i) {
        uintptr_t observed = __atomic_load_n(&seen[i], __ATOMIC_RELAXED);
        if (observed == identity) return;
        if (!observed && __atomic_compare_exchange_n(&seen[i], &observed, identity, 0, __ATOMIC_RELAXED,
                                                     __ATOMIC_RELAXED)) {
            RcRegistryPosition at = vk_exec_resource_position();
            if (!rc_registry_position_valid(at)) return;
            at.ordinal |= 1;
            VkTransferPlaneFact fact = {0};
            vk_texture_transfer_fact(target->image, at, ex->fence, &fact);
            rt_log("resource-core transfer-plane depth-write scene=%llu ordinal=%llu kind=%s image=%p "
                   "birth=%llu owner=%llu serial=%llu level=%u layer=%u layers=%u width=%u height=%u",
                   (unsigned long long)at.scene, (unsigned long long)at.ordinal, kind, (void *)target->image,
                   (unsigned long long)fact.birth, (unsigned long long)fact.owner, (unsigned long long)target->tex->serial,
                   target->level, target->base_layer, target->layers, target->width, target->height);
            return;
        }
        if (observed == identity) return;
    }
}

""" + anchor)
    marker = "        if (actual_writes & (1u << slot))\n            vk_texture_attachment_written"
    source = one(source, marker, """        if (slot == 8 && (actual_writes & (1u << slot)))
            copy_observe_depth_writer(ex, &ex->depth, "draw");
""" + marker)
    marker = "    vkCmdClearAttachments(ex->cb, 1, a, 1, &cr);\n    resource_effects_emitted();"
    source = one(source, marker, marker + """
    if (bit & 0x100) copy_observe_depth_writer(ex, target, "clear");
""".rstrip())
    marker = "    vkCmdBeginRendering(ex->cb, &ri);"
    return one(source, marker, marker + """
    if (ri.pDepthAttachment && ri.pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
        copy_observe_depth_writer(ex, &ex->depth, "initial-pass-clear");""")


def compose(parent, output):
    BASE["compose"](parent, output)
    receipt = output / "composed.json"
    proof = json.loads(receipt.read_bytes())
    transforms = {"vk_exec_xfer.c": xfer, "vk_native_image_plane.h": header, "vk_native_image_plane_memory.inc": memory, "vk_texture_uses.h": uses}
    for name, transform in transforms.items():
        key = "runtime/" + name
        path = output / "lane" / key
        content = transform(path.read_text(encoding="utf-8")).encode("utf-8")
        proof["output_sha256"][key] = sha256(content).hexdigest()
        path.write_bytes(content)
    count_file = "runtime/vk_memory.c"
    path = output / "lane" / count_file
    original = path.read_text(encoding="utf-8")
    content = one(original, "    if (frame % 600 == 0 && frame_step_world_us() >= 0) vk_exec_transfer_census_report();",
        """    static uint64_t reported_transfer_window;
    const uint64_t transfer_window = frame / 240 + 1;
    if (frame_step_world_us() >= 0 &&
        __atomic_exchange_n(&reported_transfer_window, transfer_window, __ATOMIC_RELAXED) != transfer_window)
        vk_exec_transfer_census_report();""").encode("utf-8")
    proof["output_sha256"][count_file] = sha256(content).hexdigest()
    path.write_bytes(content)
    relative = "runtime/vk_exec.c"
    original_sha = json.loads((parent / "input-manifest.json").read_bytes())["effective_source_inputs"][relative]
    raw = (parent / "inputs" / relative).read_bytes()
    assert sha256(raw).hexdigest() == original_sha
    content = exec_source(raw.decode("utf-8").replace("\r\n", "\n")).encode("utf-8")
    (output / "lane" / relative).write_bytes(content)
    proof["input_sha256"][relative] = original_sha
    proof["output_sha256"][relative] = sha256(content).hexdigest()
    lane = output / "lane.json"
    lane.write_text(json.dumps({"files":sorted(proof["output_sha256"]), "layout_changes":False}, indent=2) + "\n",
                    encoding="utf-8")
    receipt.write_text(json.dumps(proof, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    p = ArgumentParser(description=__doc__)
    p.add_argument("parent", type=Path)
    p.add_argument("output", type=Path)
    args = p.parse_args()
    compose(args.parent.resolve(strict=True), args.output)
