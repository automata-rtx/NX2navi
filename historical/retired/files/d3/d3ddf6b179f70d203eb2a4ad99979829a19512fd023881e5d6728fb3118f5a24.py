"""Bounded, opt-in receipts from ordinary copies after their Vulkan commands are recorded."""
from pathlib import Path


def one(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one transfer-census anchor: {old!r}")
    return source.replace(old, new, 1)


def xfer(source):
    block = r"""
enum TransferCensusRole { CENSUS_B2B, CENSUS_B2T, CENSUS_T2B, CENSUS_T2T, CENSUS_COPIES };
static const char *const transfer_census_names[] = {"b2b", "b2t", "t2b", "t2t"};
static uint64_t transfer_census_count[CENSUS_COPIES][2];
static uint64_t transfer_census_legs[CENSUS_COPIES][2];

static int transfer_census_enabled(void) {
    static int mode;
    int value = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (!value) {
        value = rt_knob("TRANSFER_CENSUS", "0") ? 2 : 1;
        __atomic_store_n(&mode, value, __ATOMIC_RELAXED);
    }
    return value == 2;
}

void vk_exec_transfer_census_report(void) {
    if (!transfer_census_enabled()) return;
    for (unsigned kind = 0; kind < CENSUS_COPIES; ++kind) {
        for (unsigned world = 0; world < 2; ++world) {
            rt_log("resource-core transfer-census total copy=%s world=%u originals=%llu commands=%llu",
                   transfer_census_names[kind], world,
                   (unsigned long long)__atomic_load_n(&transfer_census_count[kind][world], __ATOMIC_RELAXED),
                   (unsigned long long)__atomic_load_n(&transfer_census_legs[kind][world], __ATOMIC_RELAXED));
        }
    }
}

static void transfer_census(enum TransferCensusRole kind, int first, const char *path,
                            const Sub *src, const Sub *dst, const VkMemSpan *src_buffer,
                            const VkMemSpan *dst_buffer, const VkBufferImageCopy *layout,
                            uint64_t bytes, uint64_t src_address, uint64_t dst_address) {
    if (!transfer_census_enabled()) return;
    const unsigned world = frame_step_world_us() >= 0;
    __atomic_fetch_add(&transfer_census_legs[kind][world], 1, __ATOMIC_RELAXED);
    if (!first || __atomic_fetch_add(&transfer_census_count[kind][world], 1, __ATOMIC_RELAXED) >= 2) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    rt_log("resource-core transfer-census emitted copy=%s world=%u scene=%llu ordinal=%llu path=%s "
           "src_address=%#llx src_class=%d src_alloc=%u src_image=%p src_format=%u src_aspect=%u "
           "src_mip=%u src_layer=%u src_x=%d src_y=%d src_z=%d src_w=%u src_h=%u src_nz=%u "
           "dst_address=%#llx dst_class=%d dst_alloc=%u dst_image=%p dst_format=%u dst_aspect=%u "
           "dst_mip=%u dst_layer=%u dst_x=%d dst_y=%d dst_z=%d dst_w=%u dst_h=%u dst_nz=%u "
           "row_texels=%u image_rows=%u buffer_envelope=%llu",
           transfer_census_names[kind], world, (unsigned long long)at.scene, (unsigned long long)at.ordinal, path,
           (unsigned long long)src_address, src_buffer ? src_buffer->cls : 0, src_buffer && src_buffer->alloc,
           src ? (void *)src->img->image : NULL, src ? src->img->format : 0, src ? src->aspect : 0,
           src ? src->level : 0, src ? src->layer0 : 0, src ? src->x : 0, src ? src->y : 0, src ? src->z : 0,
           src ? src->w : 0, src ? src->h : 0, src ? src->nz : 0,
           (unsigned long long)dst_address, dst_buffer ? dst_buffer->cls : 0, dst_buffer && dst_buffer->alloc,
           dst ? (void *)dst->img->image : NULL, dst ? dst->img->format : 0, dst ? dst->aspect : 0,
           dst ? dst->level : 0, dst ? dst->layer0 : 0, dst ? dst->x : 0, dst ? dst->y : 0, dst ? dst->z : 0,
           dst ? dst->w : 0, dst ? dst->h : 0, dst ? dst->nz : 0,
           layout ? layout->bufferRowLength : 0, layout ? layout->bufferImageHeight : 0, (unsigned long long)bytes);
}
"""
    source = one(source, "} Sub;\n", "} Sub;\n" + block)
    marker = "    else vkCmdCopyImageToBuffer(ex->cb, s.img->image, VK_IMAGE_LAYOUT_GENERAL, m.buffer, 1, &c);\n"
    source = one(source, marker, marker + """    transfer_census(to_image ? CENSUS_B2T : CENSUS_T2B, 1, "copy",
                    to_image ? NULL : &s, to_image ? &s : NULL, to_image ? &m : NULL, to_image ? NULL : &m,
                    &c, size, to_image ? p->src : s.img->addr, to_image ? s.img->addr : p->src);
""")
    source = one(source, "    resource_effects_emitted();\n    ex->recorded++;\n    vk_native_plane_attachment_discard(d.img->image);",
        """    transfer_census(CENSUS_T2T, 1, s.img->samples > 1 && d.img->samples == 1 ? "resolve" :
                    same_size && same_format ? "copy" : "blit", &s, &d, NULL, NULL, NULL, 0,
                    s.img->addr, d.img->addr);
    resource_effects_emitted();
    ex->recorded++;
    vk_native_plane_attachment_discard(d.img->image);""")
    marker = "        vkCmdCopyBuffer(ex->cb, s.buffer, d.buffer, 1, &bc);\n"
    return one(source, marker, marker + """        transfer_census(CENSUS_B2B, src == p->src, "copy", NULL, NULL, &s, &d, NULL, n, src, dst);
""")


def memory(source):
    marker = "void vk_mem_shutdown(void) {\n"
    return one(source, marker, """void vk_exec_transfer_census_report(void);

""" + marker + "    vk_exec_transfer_census_report();\n")


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runtime", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for name, transform in {"vk_exec_xfer.c": xfer, "vk_memory.c": memory}.items():
        (args.output / name).write_bytes(transform((args.runtime / name).read_text(encoding="utf-8")).encode())
