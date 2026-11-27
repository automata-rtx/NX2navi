"""Retain an exact native image read through the original transfer recording."""
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-buffer-image-on-array"
PARENT_SHA = "4cfab5cd108d84c4a520b3711b48f0ed72d659df12d244d2b07c6a429b8e956d"


def digest(raw):
    return sha256(raw).hexdigest()


def replace(text, before, after):
    if text.count(before) != 1:
        raise ValueError(f"Expected one exact source anchor: {before[:100]!r}")
    return text.replace(before, after, 1)


def header(text):
    return replace(text, "uint64_t vk_texture_transfer_material_use(const VkTexImage *, uint64_t fence);", """typedef struct {
    VkImage image;
    uint64_t part, owner, serial, writer_fence;
    const char *origin, *reason;
} VkTransferImageRead;
// The selected image and any ready material stay live in this actual recording part.
VkTransferImageRead vk_texture_transfer_image_use(const VkTexImage *, uint64_t fence);
int resource_effects_buffer_prepare_image_readback(uint64_t address, uint64_t bytes, ResourceRawReadback *);""")


def texture(text):
    start = text.index("    TextureUseBatch *batch = texture_use_active", text.index("static VkNativeImageHold *texture_native_use("))
    stop = text.index("\n}\n", start)
    original = text[start:stop]
    assert original.endswith("    *batch_id = batch->id;\n    return hold;")
    common = original[original.index("    TextureNativeUse *use"):original.index("    *batch_id")]
    text = text[:start] + """    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
    texture_batch_adopt_native(batch, hold);
    *batch_id = batch->id;
    return hold;""" + text[stop:]
    text = replace(text, "static VkNativeImageHold *texture_native_use(", """// Adopt the incoming reference, or share the reference already owned by this part.
static void texture_batch_adopt_native(TextureUseBatch *batch, VkNativeImageHold *hold) {
""" + common + """}

static VkNativeImageHold *texture_native_use(""")
    start = text.index("uint64_t vk_texture_transfer_material_use")
    stop = text.index("\nvoid vk_texture_use_images", start)
    return text[:start] + """VkTransferImageRead vk_texture_transfer_image_use(const VkTexImage *selected, uint64_t fence) {
    VkTransferImageRead read = {.origin = "none", .reason = "recording"};
    if (!fence || fence != vk_exec_recording_fence() || !vk_exec_recording_command() ||
        !selected || !selected->image) return read;
    lock();
    Tex *e = nvn_hm_get(&by_addr, &selected->addr);
    while (e && &e->pub != selected) e = e->next_at;
    if (!e || e->pub.gone) read.reason = "retired";
    else if (e->pub.bound || e->bound_to) read.reason = "placed-alias";
    else {
        TextureMaterialInstance *material = content_use_image_find(e->pub.image);
        read.serial = e->t.serial;
        read.writer_fence = e->wr_fence;
        // A pending refresh owns different bytes. The ordinary resolver prepares it before the copy.
        if (from_storage(e) && !e->pub.gpu_owned && (!e->uploaded || e->up_retry))
            read.reason = "refresh-incomplete";
        else if (!material && (!e->alloc || e->sfill)) read.reason = "allocation-unproved";
        else {
            TextureUseBatch *batch = texture_use_active(fence, 1);
            if (material) {
                texture_batch_insert(batch, material, NULL);
                read.owner = material->value.id;
                read.origin = "material";
            } else {
                // init_image and the copy recorder establish GENERAL for this independent allocation.
                // Keep the exact native incarnation, including opaque pixels, through part retirement.
                VkNativeImageHold *hold = vk_native_image_acquire_owned(e->pub.image);
                VkNativeImageFact fact;
                if (!vk_native_image_fact(hold, &fact, NULL)) rt_fatal("vk: missing transfer image owner");
                texture_batch_adopt_native(batch, hold);
                read.owner = fact.generation;
                read.origin = "selected-native";
            }
            read.image = e->pub.image;
            read.part = batch->id;
            read.reason = "ready";
        }
    }
    unlock();
    return read;
}
""" + text[stop:]


def xfer(text):
    text = replace(text, "ResourceRawReadback *readback, int exact_range) {",
        "ResourceRawReadback *readback, int exact_range, int image_transfer) {")
    text = replace(text, "if (resource_effects_buffer_prepare_readback(addr, size, readback)) return 1;",
        """int prepared = image_transfer ? resource_effects_buffer_prepare_image_readback(addr, size, readback) :
                                           resource_effects_buffer_prepare_readback(addr, size, readback);
            if (prepared) return 1;""")
    # The exact-write helper appears before the row transfer include.
    text = replace(text, "enum { W_FORMAT, W_REGION", '#include "vk_copy_buffer_image.h"\n\nenum { W_FORMAT, W_REGION')
    text = replace(text, '#include "vk_copy_buffer_image.h"\n#include "vk_copy_buffer_image_rows.inc"',
        '#include "vk_copy_buffer_image_rows.inc"')
    text = replace(text, "prepare_gpu_write(r, addr, size, span, readback, 1);",
        "prepare_gpu_write(r, addr, size, span, readback, 1, 0);")
    begin = text.index("static int transfer_view_format(")
    end = text.index("\nstatic const char *transfer_selection_reason", begin)
    helper = text[begin:end]
    text = text[:begin] + text[end:]
    text = replace(text, "static void copy_buffer_image(", helper + "\nstatic void copy_buffer_image(")
    text = replace(text, """    const uint64_t image_part = !to_image && s.img->samples == 1 && !s.img->bound &&
        (s.img->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && (!p->has_view || !p->view.set_format || p->view.format == p->tex->d.format) ?
        vk_texture_transfer_material_use(s.img, ex->fence) : 0;
    if (padded_write) rows = image_rows_begin(p->src, &pitch, &m, image_part != 0);""",
        """    VkTransferImageRead image_read = {.origin = "none", .reason = "encoded-region"};
    TexVkFormat format;
    const int exact_encoding = tex_vk_format(p->tex->d.format, &format) && s.img->format == format.vk &&
        transfer_view_format(p->tex, &p->view, p->has_view, s.img->format);
    if (!to_image && s.img->samples == 1 && !s.img->skip && s.aspect == s.img->aspect &&
        (s.img->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && exact_encoding)
        image_read = vk_texture_transfer_image_use(s.img, ex->fence);
    if (padded_write) rows = image_rows_begin(p->src, &pitch, &m, image_read.part != 0);""")
    text = replace(text, """        const int projected = image_part && !padded_write && vk_regular_raw_readback(p->src, pitch.size, &m, &readback);""",
        """        const int projected = image_read.part && !padded_write && vk_regular_raw_readback(p->src, pitch.size, &m, &readback);""")
    text = replace(text, "projected ? &readback : NULL, !padded_write);",
        "projected ? &readback : NULL, !padded_write, 1);")
    text = replace(text, """    TexVkFormat format;
    if (to_image""", """    if (to_image""")
    return replace(text, """        vkCmdCopyImageToBuffer(ex->cb, s.img->image, VK_IMAGE_LAYOUT_GENERAL, m.buffer, 1, &c);
        if (projected_rows) image_rows_host_barrier(ex, &m, pitch.size);
        image_copy_destination_trace(p->src, &s, &pitch, &m, image_part, projected_rows);""",
        """        const VkImage input = image_read.part ? image_read.image : s.img->image;
        vkCmdCopyImageToBuffer(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, m.buffer, 1, &c);
        if (projected_rows) image_rows_host_barrier(ex, &m, pitch.size);
        image_copy_destination_trace(p->src, &s, &pitch, &m, &image_read, projected_rows);""")


def rows(text):
    text = replace(text, "bound ? &readback : NULL, 1);", "bound ? &readback : NULL, 1, 1);")
    text = replace(text, "const VkMemSpan *span, uint64_t part, uint64_t projected)", """const VkMemSpan *span, const VkTransferImageRead *read, uint64_t projected)""")
    text = replace(text, '''           "image=%p format=%u aspect=%u width=%u height=%u depth=%u address=%#llx buffer=%p offset=%llu "''',
        '''           "origin=%s source_reason=%s source_owner=%llu source_serial=%llu source_writer_fence=%llu "
           "image=%p format=%u aspect=%u width=%u height=%u depth=%u address=%#llx buffer=%p offset=%llu "''')
    return replace(text, """           projected ? "public-readback" : part ? "destination-unproved" : "source-unproved", world,
           (unsigned long long)at.scene, (unsigned long long)at.ordinal, (unsigned long long)part,
           (void *)source->img->image,""",
        """           projected ? "public-readback" : read->part ? "destination-unproved" : "source-unproved", world,
           (unsigned long long)at.scene, (unsigned long long)at.ordinal, (unsigned long long)read->part,
           read->origin, read->reason, (unsigned long long)read->owner, (unsigned long long)read->serial,
           (unsigned long long)read->writer_fence, (void *)(read->part ? read->image : source->img->image),""")


def effects(text):
    text = replace(text, "    ResourceRawReadback raw_readback;\n} EffectActual;",
        "    ResourceRawReadback raw_readback;\n    unsigned image_readback;\n} EffectActual;")
    text = replace(text, "int resource_effects_buffer_prepare_readback(uint64_t address, uint64_t bytes, ResourceRawReadback *readback) {",
        """static int buffer_prepare_readback(uint64_t address, uint64_t bytes, ResourceRawReadback *readback, unsigned image) {""")
    text = replace(text, "    a->raw_readback = *readback;\n    *readback =",
        "    a->raw_readback = *readback;\n    a->image_readback = image;\n    *readback =")
    text = replace(text, "int resource_effects_buffer_result_take(", """int resource_effects_buffer_prepare_readback(uint64_t address, uint64_t bytes, ResourceRawReadback *readback) {
    return buffer_prepare_readback(address, bytes, readback, 0);
}

int resource_effects_buffer_prepare_image_readback(uint64_t address, uint64_t bytes, ResourceRawReadback *readback) {
    return buffer_prepare_readback(address, bytes, readback, 1);
}

int resource_effects_buffer_result_take(""")
    return replace(text, """                if (vk_regular_buffer_trace()) {
                    static uint32_t traced;
                    if (__atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 128)
                        rt_log("resource-core regular-device projection scene=%llu ordinal=%llu address=%#llx range=%llu disposition=%s",""",
        """                const unsigned transfer = a->image_readback;
                if (transfer ? rt_knob("BUFFER_IMAGE_TRACE", "0") : vk_regular_buffer_trace()) {
                    static uint32_t traced[2];
                    if (__atomic_fetch_add(&traced[transfer != 0], 1, __ATOMIC_RELAXED) < 128)
                        rt_log("resource-core %s projection scene=%llu ordinal=%llu address=%#llx range=%llu disposition=%s",
                               transfer ? "buffer-image" : "regular-device",""")


def main():
    proof = json.loads((PARENT / "verified-build.json").read_bytes())
    archive = PARENT / "source-overlay.zip"
    raw = (PARENT / "input-manifest.json").read_bytes()
    assert proof["sha256"] == PARENT_SHA and digest(raw) == proof["input_manifest_sha256"]
    assert digest(archive.read_bytes()) == proof["archive_sha256"]
    transforms = {
        "vk_copy_buffer_image.h": header, "vk_copy_buffer_image_rows.inc": rows,
        "vk_texture_uses.h": texture, "vk_exec_xfer.c": xfer,
        "resource_command_effects.c": effects,
    }
    effective = json.loads(raw)["effective_source_inputs"]
    files = {}
    with ZipFile(archive) as source:
        for basename, transform in transforms.items():
            name = "runtime/" + basename
            before = source.read(name)
            assert digest(before) == effective[name]
            files[name] = transform(before.decode().replace("\r\n", "\n")).encode()
    hashes = {name: {"sha256": digest(body)} for name, body in sorted(files.items())}
    out = HERE.parent / "resource-core-hybrid-native-image-readback" / "source" / digest(json.dumps(hashes).encode())[:16]
    (out / "runtime").mkdir(parents=True, exist_ok=True)
    for name, body in files.items():
        file = out / name
        if file.exists():
            assert file.read_bytes() == body
        else:
            file.write_bytes(body)
    (out / "composition-manifest.json").write_text(json.dumps({
        "parent_exe_sha256": PARENT_SHA, "layout_changes": False, "files": hashes}, indent=2) + "\n", encoding="utf-8")
    print(out)


if __name__ == "__main__":
    main()
