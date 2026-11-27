"""Compose the exact pitched buffer/image footprint on the accepted GPA runtime."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-finite-gpa-on-mirror"
PARENT_SHA = "68f69401bc053ed05a8f4792f415accae5c5281c18ee1ab573e092eee26ef462"
ACTIVE = HERE.parent / "resource-core-hybrid-bound-buffer-on-footprint"
ACTIVE_SHA = "50ad4c9a2520771a4ac95ad5be6d26abd922e0191ca4b06e4b39f91edc4c1a20"
ARRAY = HERE.parent / "resource-core-hybrid-converted-arrays"
ARRAY_SHA = "ba192f3f666e9956a26ddc7442007c95f2cace0f4ed560f4a175eaa428fe8c52"


def digest(data):
    return sha256(data).hexdigest()


def replace(text, before, after):
    if text.count(before) != 1:
        raise ValueError(f"Source anchor has changed: {before[:100]!r}")
    return text.replace(before, after, 1)


def transform(text):
    first = text.index("typedef struct {\n    uint64_t row_bytes, stride, rows, size;")
    end = text.index("// The envelope includes only padding between touched rows.", first)
    text = text[:first] + '#include "vk_copy_buffer_image_pitch.inc"\n\n' + text[end:]
    text = replace(text, "static void guest_written_cb(void *arg) {\n    Range *r = arg;", "static void guest_written_apply(Range *r) {")
    text = replace(text, '''    free(r);
}

static void guest_written_cancel(void *arg, int may_have_executed) {
    Range *r = arg;
    if (r->authority.id) rc_registry_write_abandon(rc_registry_runtime(), r->authority, may_have_executed);
    free(r);
}''', '''}

static void guest_written_cb(void *arg) {
    guest_written_apply(arg);
    free(arg);
}

static void guest_written_abandon(Range *r, int may_have_executed) {
    if (r->authority.id) rc_registry_write_abandon(rc_registry_runtime(), r->authority, may_have_executed);
}

static void guest_written_cancel(void *arg, int may_have_executed) {
    guest_written_abandon(arg, may_have_executed);
    free(arg);
}''')
    text = replace(text, '''static Range *begin_gpu_write_qualified(uint64_t addr, uint64_t size, const VkMemSpan *span,
                                        ResourceRawReadback *readback) {
    Range *r = malloc(sizeof *r);
    if (!r) rt_fatal("vk: out of memory");
''', '''static int prepare_gpu_write(Range *r, uint64_t addr, uint64_t size, const VkMemSpan *span,
                              ResourceRawReadback *readback, int exact_range) {
''')
    text = replace(text, ".cpu_visible = vk_mem_cpu_visible_span(span, addr, size)};",
                         ".cpu_visible = exact_range && vk_mem_cpu_visible_span(span, addr, size)};")
    text = replace(text, "if (resource_effects_buffer_prepare_readback(addr, size, readback)) return r;",
                         "if (resource_effects_buffer_prepare_readback(addr, size, readback)) return 1;")
    text = replace(text, '''        rc_registry_write_begin(rc_registry_runtime(), (RcSourceRange){1, addr, size}, RC_REGISTRY_BUFFER, &r->authority);
    return r;
}''', '''        rc_registry_write_begin(rc_registry_runtime(), (RcSourceRange){1, addr, size}, RC_REGISTRY_BUFFER, &r->authority);
    return 0;
}

static Range *begin_gpu_write_qualified(uint64_t addr, uint64_t size, const VkMemSpan *span,
                                        ResourceRawReadback *readback) {
    Range *r = malloc(sizeof *r);
    if (!r) rt_fatal("vk: out of memory");
    prepare_gpu_write(r, addr, size, span, readback, 1);
    return r;
}''')
    text = replace(text, "uint64_t addr, uint64_t *size, VkBufferImageCopy *c,",
                         "uint64_t addr, BufferImagePitch *out, VkBufferImageCopy *c,")
    text = replace(text, "    *size = pitch.size;\n    VkMemSpan m;", "    *out = pitch;\n    VkMemSpan m;")
    text = replace(text, "static void copy_buffer_image(VkExec *ex, const p_copy_b2t *p, int to_image) {",
                   '#include "vk_copy_buffer_image.h"\n#include "vk_copy_buffer_image_rows.inc"\n'
                   '#include "vk_copy_buffer_image_snapshot.inc"\n\n'
                   'static void copy_buffer_image(VkExec *ex, const p_copy_b2t *p, int to_image) {')
    text = replace(text, '''    uint64_t size;
    VkBufferImageCopy c;
    VkMemSpan m;
    if (!buffer_side(ex, &s, p->src, &size, &c, &m)) return;
    vk_mem_count(m.cls, to_image ? VK_MUSE_COPY_SRC : VK_MUSE_GPU_WRITE, size);''', '''    BufferImagePitch pitch;
    VkBufferImageCopy c;
    VkMemSpan m;
    if (!buffer_side(ex, &s, p->src, &pitch, &c, &m)) return;
    vk_mem_count(m.cls, to_image ? VK_MUSE_COPY_SRC : VK_MUSE_GPU_WRITE, pitch.row_bytes * pitch.rows);''')
    text = replace(text, "    Range *write = to_image ? NULL : begin_gpu_write(p->src, size, &m);", '''    ImageRowsWrite *rows = NULL;
    const int padded_write = !to_image && buffer_image_runs(&pitch) > 1;
    const uint64_t image_part = !to_image && s.img->samples == 1 && !s.img->bound &&
        (s.img->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && (!p->has_view || !p->view.set_format || p->view.format == p->tex->d.format) ?
        vk_texture_transfer_material_use(s.img, ex->fence) : 0;
    if (padded_write) rows = image_rows_begin(p->src, &pitch, &m, image_part != 0);
    uint64_t projected_rows = rows ? rows->projected : 0;
    Range *write = NULL;
    if (!to_image && !rows) {
        write = malloc(sizeof *write);
        if (!write) rt_fatal("vk: allocating texture readback disposition");
        ResourceRawReadback readback = {0};
        const int projected = image_part && !padded_write && vk_regular_raw_readback(p->src, pitch.size, &m, &readback);
        projected_rows = prepare_gpu_write(write, p->src, pitch.size, &m, projected ? &readback : NULL, !padded_write);
    }
''')
    text = replace(text, '''    if (to_image) vkCmdCopyBufferToImage(ex->cb, m.buffer, s.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    else vkCmdCopyImageToBuffer(ex->cb, s.img->image, VK_IMAGE_LAYOUT_GENERAL, m.buffer, 1, &c);''', '''    const VkBufferImageCopy original_region = c;
    VkBuffer source_buffer = m.buffer;
    uint64_t source_part = 0;
    const char *source_decline = "view-or-selection";
    TexVkFormat format;
    if (to_image && s.img->samples == 1 && s.img->aspect == s.aspect &&
        tex_vk_format(p->tex->d.format, &format) && s.img->format == format.vk &&
        (!p->has_view || !p->view.set_format || p->view.format == p->tex->d.format) &&
        (s.img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        (void)image_copy_source_snapshot(ex, p->src, &pitch, &m, &s, &c, &source_buffer, &source_part, &source_decline);
    if (to_image) {
        vkCmdCopyBufferToImage(ex->cb, source_buffer, s.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        image_copy_source_trace(p->src, &s, &pitch, &c, m.buffer, source_buffer, source_part, source_decline);
    } else {
        vkCmdCopyImageToBuffer(ex->cb, s.img->image, VK_IMAGE_LAYOUT_GENERAL, m.buffer, 1, &c);
        if (projected_rows) image_rows_host_barrier(ex, &m, pitch.size);
        image_copy_destination_trace(p->src, &s, &pitch, &m, image_part, projected_rows);
    }''')
    text = replace(text, "&c, size, to_image ? p->src : s.img->addr, to_image ? s.img->addr : p->src);",
                         "&original_region, pitch.size, to_image ? p->src : s.img->addr, to_image ? s.img->addr : p->src);")
    text = replace(text, "    else vk_mem_gpu_wrote(&m, size), end_gpu_write(ex, write);", '''    else if (rows) image_rows_end(ex, rows, &pitch, &m);
    else {
        image_rows_writeback(&pitch, &m);
        end_gpu_write(ex, write);
    }''')
    return replace(text, '''        return effect_emit_range(emit, ctx, p->src, pitch.size, RC_REGISTRY_BUFFER);
    }
    case OP_REPORT_COUNTER:''', '''        if (pitch.size > UINT64_MAX - p->src) return 0;
        const uint64_t runs = buffer_image_runs(&pitch), bytes = buffer_image_run_bytes(&pitch);
        if (runs > COPY_PUBLIC_ROW_LIMIT) return effect_emit_range(emit, ctx, p->src, pitch.size, RC_REGISTRY_BUFFER);
        for (uint64_t i = 0; i < runs; ++i)
            if (!effect_emit_range(emit, ctx, p->src + i * pitch.stride, bytes, RC_REGISTRY_BUFFER)) return 0;
        return 1;
    }
    case OP_REPORT_COUNTER:''')


def main(parent, parent_sha, out):
    proof = json.loads((parent / "verified-build.json").read_bytes())
    raw_manifest = (parent / "input-manifest.json").read_bytes()
    archive_file = parent / "source-overlay.zip"
    assert proof["sha256"] == parent_sha and digest(raw_manifest) == proof["input_manifest_sha256"]
    assert digest(archive_file.read_bytes()) == proof["archive_sha256"]
    expected = json.loads(raw_manifest)["effective_source_inputs"]
    with ZipFile(archive_file) as archive:
        names = ("runtime/vk_exec_xfer.c", "runtime/vk_exec_draw.c", "runtime/vk_texture_uses.h")
        raw = {name: archive.read(name) for name in names}
    assert all(digest(source) == expected[name] for name, source in raw.items())
    xfer, draw, uses = (raw[name].decode().replace("\r\n", "\n") for name in names)
    draw = replace(draw, 'static uint8_t *scratch(VkExec *ex, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {', '''#include "vk_copy_buffer_image.h"

uint8_t *vk_regular_transfer_scratch(VkExec *ex, uint64_t bytes, VkBuffer *buffer,
                                      VkDeviceSize *offset, void **storage) {
    if (!ex->dc) ex->dc = dc;
    uint8_t *data;
    if (scratch_try(ex, bytes, buffer, offset, &data, NULL) != VK_SUCCESS) return NULL;
    CbRes *owner = cb_res(ex);
    *storage = owner->chunks[owner->nchunks - 1].use;
    return data;
}

static uint8_t *scratch(VkExec *ex, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {''')
    draw = replace(draw, '''    fallback_count = 0;
    if (!Z.ready) return;''', '''    fallback_count = 0;
    // A recorded transfer can use replay scratch without creating any draw stand-ins.
    const RcAdmissionVector all_scratch = {.amount = {[RC_BUDGET_RAM] = UINT64_MAX}};
    scratch_reclaim(NULL, &all_scratch);
    if (!Z.ready) return;''')
    draw = replace(draw, '''    for (int i = 0; i < nspare_chunk; i++) resource_core_vma_destroy_buffer(c->vma, spare_chunk[i].buf, spare_chunk[i].alloc);
    nspare_pool = nspare_chunk = 0;''', '''    nspare_pool = 0;''')
    uses = replace(uses, 'void vk_texture_use_images(const VkImage *images, size_t count) {', '''#include "vk_copy_buffer_image.h"

uint64_t vk_texture_transfer_material_use(const VkTexImage *selected, uint64_t fence) {
    if (!fence || fence != vk_exec_recording_fence() || !selected || !selected->image) return 0;
    lock();
    uint64_t part = 0;
    TextureMaterialInstance *material = content_use_image_find(selected->image);
    if (!selected->gone && material && vk_texture_image_live_locked(selected)) {
        TextureUseBatch *batch = texture_use_active(fence, 1);
        if (batch) {
            texture_batch_insert(batch, material, NULL);
            part = batch->id;
        }
    }
    unlock();
    return part;
}

void vk_texture_use_images(const VkImage *images, size_t count) {''')
    paths = {names[0]: transform(xfer).encode(), names[1]: draw.encode(), names[2]: uses.encode(),
             "runtime/vk_copy_buffer_image.h": (HERE / "copy_capture.h").read_bytes(),
             "runtime/vk_copy_buffer_image_pitch.inc": (HERE / "copy_pitch.inc").read_bytes(),
             "runtime/vk_copy_buffer_image_rows.inc": (HERE / "copy_rows.inc").read_bytes(),
             "runtime/vk_copy_buffer_image_snapshot.inc": (HERE / "copy_snapshot.inc").read_bytes()}
    hashes = {name: {"sha256": digest(raw)} for name, raw in paths.items()}
    for name, raw in paths.items():
        path = out / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.is_file():
            assert path.read_bytes() == raw, path
        else:
            path.write_bytes(raw)
    (out / "composition-manifest.json").write_text(json.dumps({"parent_exe_sha256": parent_sha,
        "layout_changes": False, "files": hashes}, indent=2) + "\n", encoding="utf-8")
    print(out)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--immutable-gpa", action="store_true", help="reconstruct the original 68f packet")
    parser.add_argument("--array", action="store_true", help="compose after the accepted converted array packet")
    args = parser.parse_args()
    if args.immutable_gpa:
        main(PARENT, PARENT_SHA, HERE / "source-projection")
    elif args.array:
        main(ARRAY, ARRAY_SHA, HERE / "source-projection-on-ba192f3f")
    else:
        main(ACTIVE, ACTIVE_SHA, HERE / "source-projection-on-50ad-final")
