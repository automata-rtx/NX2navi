"""Join real pool image bindings to the existing native image and pool lifetimes."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent


def one(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one existing placement anchor: {old[:120]}")
    return source.replace(old, new, 1)


def texture(source):
    marker = "static int pool_fits(VkCtx *c, const Tex *e,"
    source = one(source, marker, "static int pool_fits(const Tex *e,")
    marker = """    VmaAllocationInfo info;
    vmaGetAllocationInfo(c->vma, sp->alloc, &info);
    return req->memoryTypeBits >> info.memoryType & 1;"""
    source = one(source, marker, "    return 1;  // Binding rechecks the current physical allocation and its memory type under the pool lock.")
    source = one(source, "pool_fits(c, e, &req, guest_size, &sp)", "pool_fits(e, &req, guest_size, &sp)")
    source = one(source, "pool_fits(c, e, q, L.size, &sp)", "pool_fits(e, q, L.size, &sp)")
    marker = "    if (vmaBindImageMemory2(c->vma, sp.alloc, sp.alloc_offset, img, NULL) != VK_SUCCESS) return 0;"
    source = one(source, marker, "    if (!vk_native_pool_image_bind(&e->t, &sp, img, &req, &e->native_placement)) return 0;")
    marker = """    else if (native_custody_shape(e) || e->native_placement.original.interval.mapping)
        vk_native_image_place(img, &e->native_placement);"""
    return one(source, marker, """    else if (!e->bound_to && (native_custody_shape(e) || e->native_placement.original.interval.mapping))
        vk_native_image_place(img, &e->native_placement);""")


def custody(source):
    marker = "    unsigned uses;\n    int output_plane;"
    source = one(source, marker, "    PoolRec *pool_placement;\n    struct VkNativeImageHold *pool_next;\n" + marker)
    anchor = "void vk_native_image_begin(VkImage image) {"
    body = (HERE / "pool_image_bind.inc").read_text(encoding="utf-8-sig").rstrip() + "\n\n"
    return one(source, anchor, body + anchor)


def header(source):
    anchor = "void vk_native_image_place(VkImage image, const VkNativePlacement *placement);"
    return one(source, anchor, anchor + """
// Success retains the actual pool allocation. Failure lets the caller create independent native storage.
int vk_native_pool_image_bind(const tex_t *, const VkMemSpan *, VkImage, const VkMemoryRequirements *,
                              VkNativePlacement *);
""")


def memory(source):
    source = one(source, "    uint32_t native_refs, mirror_use_refs;",
        "    uint32_t native_refs, mirror_use_refs;\n    struct VkNativeImageHold *bound_images;")
    begin = source.index("static void destroy_dead(")
    end = source.index("\n}\n", begin)
    body = source[begin:end]
    body = one(body, "        free(d->native);\n", "")
    body = one(body, "        native_plane_forget(d->native);",
        "        native_image_lock();\n        native_plane_forget(d->native);\n        plat_rmutex_unlock(&cmd_lock);")
    marker = "    if (d->reclaim_bytes)"
    body = one(body, marker, """    if (d->native) {
        PoolRec *pool = d->native->pool_placement;
        if (pool) {
            // Keep the actual memory reference and placement registered until Vulkan destroys the image.
            native_image_lock();
            VkNativeImageHold **link = &pool->bound_images;
            while (*link && *link != d->native) link = &(*link)->pool_next;
            if (!*link) rt_fatal("vk: retiring bound image lost its placement");
            *link = d->native->pool_next;
            plat_rmutex_unlock(&cmd_lock);
            destroy_rec(c, pool);
        }
        free(d->native);
    }
""" + marker)
    return source[:begin] + body + source[end:]


def compose(parent, output):
    proof = json.loads((parent / "verified-build.json").read_bytes())
    setup = (parent / "input-manifest.json").read_bytes()
    archive_path = parent / "source-overlay.zip"
    assert sha256(setup).hexdigest() == proof["input_manifest_sha256"]
    assert sha256(archive_path.read_bytes()).hexdigest() == proof["archive_sha256"]
    manifest = json.loads(setup)
    transforms = {"vk_texture.c": texture, "vk_memory.c": memory, "vk_native_custody.h": header,
                  "vk_native_custody_memory.inc": custody}
    inputs, outputs = {}, {}
    with ZipFile(archive_path) as archive:
        for name, transform in transforms.items():
            key = "runtime/" + name
            raw = archive.read(key) if key in manifest["source_overlay"] else (parent / "inputs" / key).read_bytes()
            inputs[key] = sha256(raw).hexdigest()
            assert inputs[key] == manifest["effective_source_inputs"][key]
            changed = transform(raw.decode("utf-8").replace("\r\n", "\n")).encode("utf-8")
            outputs[key] = sha256(changed).hexdigest()
            path = output / "lane" / key
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(changed)
    for name, data in {"composed.json": {"parent": proof["sha256"], "input_sha256": inputs, "output_sha256": outputs},
                       "lane.json": {"files": sorted(outputs), "layout_changes": False}}.items():
        (output / name).write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    compose(args.parent.resolve(strict=True), args.output)
