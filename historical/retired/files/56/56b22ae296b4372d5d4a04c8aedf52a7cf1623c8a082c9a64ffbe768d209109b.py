"""Assemble the original direct same-format native-image copy changes."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
ADAPTER = HERE / "donor-adapter"


def one(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one original copy anchor: {old[:150]}")
    return source.replace(old, new, 1)


def bounded_buffer_layout(source):
    pitch_api = (ADAPTER / "buffer_image_pitch.inc").read_text(encoding="utf-8")
    marker = "// Buffer side of a texture <-> buffer copy:"
    a = source.index(marker)
    b = source.index("static void present_transfer_write(",a)
    body = r"""// The envelope includes only padding between touched rows. The footprint records useful bytes separately.
static int buffer_side(const VkExec *ex, const Sub *s, uint64_t addr, uint64_t *size, VkBufferImageCopy *c,
                       VkMemSpan *span) {
    BufferImagePitch pitch;
    int result = buffer_image_pitch(s->w, s->h, s->nz, s->bw, s->bh, s->bpb, ex->copy_stride, &pitch);
    if (result != COPY_PITCH_OK) {
        warn_once(W_REGION, "texture copy pitch does not fit the selected meaningful rows: skipped");
        return 0;
    }
    *size = pitch.size;
    VkMemSpan m;
    if (!addr || pitch.size > UINT64_MAX - addr || !vk_mem_resolve(addr, pitch.size, &m) ||
        m.avail < pitch.size || pitch.size > UINT64_MAX - m.offset) {
        warn_once(W_BUFFER, "texture copy buffer %#llx (%llu bytes) is not one backed span: skipped",
                  (unsigned long long)addr, (unsigned long long)pitch.size);
        return 0;
    }
    VK_MEM_PICK(m);
    *span = m;
    *c = (VkBufferImageCopy){.bufferOffset = m.offset, .bufferRowLength = pitch.row_length,
        .bufferImageHeight = pitch.image_height, .imageSubresource = sub_layers(s),
        .imageOffset = sub_offset(s), .imageExtent = sub_extent(s)};
    return 1;
}

"""
    # Keep old conservative write declarations until a live row provider can be joined.
    # Compile the same pitch bounds in declaration and actual emission.
    source = source[:a] + pitch_api[:pitch_api.index("static uint64_t buffer_image_runs")] + body + source[b:]
    a = source.index("        uint64_t wb =", source.index("int vk_exec_xfer_effects("))
    b = source.index("\n    }\n    case OP_REPORT_COUNTER:",a)
    body = """        const uint32_t nz = p->r.depth > 0 ? (uint32_t)p->r.depth : 1;
        BufferImagePitch pitch;
        int result = buffer_image_pitch((uint32_t)p->r.width, (uint32_t)p->r.height, nz,
                                        bw, bh, bpb, ex->copy_stride, &pitch);
        if (result != COPY_PITCH_OK) return result == COPY_PITCH_INVALID;
        return effect_emit_range(emit, ctx, p->src, pitch.size, RC_REGISTRY_BUFFER);"""
    return source[:a] + body + source[b:]


def extend_census(source):
    marker = '           "row_texels=%u image_rows=%u buffer_envelope=%llu",'
    source = one(source, marker, """           "row_texels=%u image_rows=%u buffer_envelope=%llu src_buffer=%p dst_buffer=%p src_offset=%llu dst_offset=%llu "
           "src_direct_import=%d dst_direct_import=%d src_type=%u dst_type=%u src_samples=%u dst_samples=%u",""")
    marker = '           layout ? layout->bufferRowLength : 0, layout ? layout->bufferImageHeight : 0, (unsigned long long)bytes);'
    return one(source, marker, """           layout ? layout->bufferRowLength : 0, layout ? layout->bufferImageHeight : 0, (unsigned long long)bytes,
           src_buffer ? (void *)src_buffer->buffer : NULL, dst_buffer ? (void *)dst_buffer->buffer : NULL,
           (unsigned long long)(src_buffer ? src_buffer->offset : 0),
           (unsigned long long)(dst_buffer ? dst_buffer->offset : 0),
           src_buffer && vk_mem_cpu_visible_span(src_buffer, src_address, bytes),
           dst_buffer && vk_mem_cpu_visible_span(dst_buffer, dst_address, bytes),
           src ? (unsigned)src->img->type : 0, dst ? (unsigned)dst->img->type : 0,
           src ? src->img->samples : 0, dst ? dst->img->samples : 0);""")


def report_during_world(source):
    marker = "void vk_exec_transfer_census_report(void);\n"
    source = one(source, marker, "")
    anchor = "void vk_mem_census(uint64_t frame) {"
    return one(source, anchor, marker + "\n" + anchor + """
    if (frame % 600 == 0 && frame_step_world_us() >= 0) vk_exec_transfer_census_report();""")


def xfer(source):
    source = extend_census(bounded_buffer_layout(source))
    helper = (ADAPTER / "vk_transfer_plane.inc").read_text(encoding="utf-8")
    anchor = "static void copy_t2t(VkExec *ex, const p_copy_t2t *p) {"
    source = one(source, anchor, helper + "\n" + anchor)
    before = "    vk_exec_barrier(ex);\n    if (s.img->samples > 1 && d.img->samples == 1) {"
    source = one(source, before, """    vk_exec_barrier(ex);
    NativeTransferSource retained = {0};
    VkImagePlaneWrite output = {0};
    int projected = 0;
    if (same_size && same_format && s.img->image != d.img->image && s.aspect == d.aspect &&
        (d.img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
        transfer_plane_shape(&s, p->src, &p->sv, p->has_sv) &&
        transfer_plane_shape(&d, p->dst, &p->dv, p->has_dv)) {
        retained = transfer_source(&s, p, ex->fence);
        if (retained.image) {
            const int whole = !d.x && !d.y && d.w == d.img->width && d.h == d.img->height;
            const VkImageSubresourceRange range = {dl.aspectMask, dl.mipLevel, 1, dl.baseArrayLayer, dl.layerCount};
            if (!vk_texture_plane_copy_prepare(p->dst, d.img, range, &retained.plane, retained.projected,
                                               whole, ex->fence, &output, &projected))
                transfer_plane_decline("destination-unproved", &s, &d);
        } else transfer_plane_decline("source-unproved", &s, &d);
    }
    if (s.img->samples > 1 && d.img->samples == 1) {""")
    marker = "        vkCmdCopyImage(ex->cb, s.img->image, VK_IMAGE_LAYOUT_GENERAL, d.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);"
    source = one(source, marker, """        VkImage input = output.native ? retained.image->image : s.img->image;
        vkCmdCopyImage(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, d.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);""")
    marker = "    vk_native_plane_attachment_discard(d.img->image);\n    native_copy_destination(ex, &d, VK_NATIVE_INIT_IMAGE_COPY);"
    return one(source, marker, """    int owned = output.native && (projected ? vk_texture_plane_issued(&output, OP_COPY_T2T) :
                                                       vk_native_plane_copy_issued(&output));
    if (owned) transfer_plane_receipt(&retained, &output, &s, &d, projected);
    else {
        vk_native_plane_attachment_discard(d.img->image);
        vk_native_plane_revoke(d.img->image);
    }
    native_copy_destination(ex, &d, VK_NATIVE_INIT_IMAGE_COPY);""")


def uses(source):
    marker = "int vk_texture_plane_issued(const VkImagePlaneWrite *write, unsigned opcode) {"
    body = (ADAPTER / "copy_prepare.inc").read_text(encoding="utf-8")
    return one(source, marker, body + "\n" + marker)


def header(source):
    marker = "int vk_native_plane_write(const VkImagePlaneWrite *);"
    return one(source, marker, marker + """
int vk_texture_plane_copy_prepare(const tex_t *, const VkTexImage *, VkImageSubresourceRange,
    const VkImagePlane *source, int source_projected, int whole, uint64_t fence, VkImagePlaneWrite *, int *projected);
int vk_native_plane_copy_issued(const VkImagePlaneWrite *);""")


def memory(source):
    source = one(source, "int vk_native_plane_write(const VkImagePlaneWrite *write) {",
        "static int native_plane_record_write(const VkImagePlaneWrite *write, int project) {")
    marker = """    if (current) {
        // The issued command advances the independent native version only with a whole write or a proved prior"""
    source = one(source, marker, """    int physical = 0;
    if (current) {
        // The issued command advances the independent native version only with a whole write or a proved prior""")
    marker = "        rc_registry_native_attachment_write(rc_registry_runtime(), (RcRegistryImageBinding){native, p->owner}, p->birth,"
    source = one(source, marker, marker.replace("        rc_registry", "        physical = rc_registry"))
    marker = "    if (current) {\n        resource_effects_image_written_interval(native, p->interval);"
    source = one(source, marker, """    if (current && project) {
        resource_effects_image_written_interval(native, p->interval);""")
    marker = "    if (current) {\n        hold->plane.output = write->output;"
    source = one(source, marker, """    if (current && project) {
        hold->plane.output = write->output;""")
    marker = """    plat_rmutex_unlock(&cmd_lock);
    return current;
}

static RcRegistryImageBinding plane_binding"""
    return one(source, marker, """    plat_rmutex_unlock(&cmd_lock);
    return project ? current : physical;
}

int vk_native_plane_write(const VkImagePlaneWrite *write) {
    return native_plane_record_write(write, 1);
}

int vk_native_plane_copy_issued(const VkImagePlaneWrite *write) {
    RcRegistryPosition issued = vk_exec_resource_position();
    issued.ordinal |= 1;
    return write->native && !rc_registry_position_compare(issued, write->output) &&
        native_plane_record_write(write, 0);
}

static RcRegistryImageBinding plane_binding""")


def compose(parent, output):
    proof = json.loads((parent / "verified-build.json").read_bytes())
    setup = (parent / "input-manifest.json").read_bytes()
    archive_path = parent / "source-overlay.zip"
    assert sha256(setup).hexdigest() == proof["input_manifest_sha256"]
    assert sha256(archive_path.read_bytes()).hexdigest() == proof["archive_sha256"]
    manifest = json.loads(setup)
    transforms = {"vk_exec_xfer.c": xfer, "vk_texture_uses.h": uses, "vk_native_image_plane.h": header,
                  "vk_native_image_plane_memory.inc": memory, "vk_memory.c": report_during_world}
    inputs, outputs = {}, {}
    with ZipFile(archive_path) as z:
        for name, transform in transforms.items():
            key = "runtime/" + name
            raw = z.read(key) if key in manifest["source_overlay"] else (parent / "inputs" / key).read_bytes()
            inputs[key] = sha256(raw).hexdigest()
            assert inputs[key] == manifest["effective_source_inputs"][key]
            changed = transform(raw.decode().replace("\r\n", "\n")).encode()
            outputs[key] = sha256(changed).hexdigest()
            path = output / "lane" / key
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(changed)
    for name, data in {"composed.json": {"parent": proof["sha256"], "input_sha256": inputs, "output_sha256": outputs},
                       "lane.json": {"files": sorted(outputs), "layout_changes": False}}.items():
        (output / name).write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    ap = ArgumentParser(description=__doc__)
    ap.add_argument("parent", type=Path)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    compose(args.parent, args.output)
