"""Compose the ordinary converted array provider over exact parent sources."""
import argparse
import hashlib
import json
from pathlib import Path


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"expected one source anchor: {old!r}")
    return text.replace(old, new)


def sample_source(text):
    text = replace_once(text, "static uint8_t counts[4][CPU_SAMPLE_REASON_COUNT]", "static uint8_t counts[5][CPU_SAMPLE_REASON_COUNT]")
    text = replace_once(text,
        "uint8_t *reports = counts[read->astc_policy ? 3 : read->layers > 1 ? 2 : read->levels > 1];",
        "unsigned sample_class = read->astc_policy ? 3 + (read->layers > 1) : read->layers > 1 ? 2 : read->levels > 1;\n"
        "    uint8_t *reports = counts[sample_class];")
    text = replace_once(text, "if (array || native.vk == native.ideal)", "if (native.vk == native.ideal)")
    text = replace_once(text, "(!view->set_target || view->target == d->target) &&",
        "(!view->set_target || view->target == d->target ||\n"
        "         (*astc_policy && array && view->target == NVN_TEXTURE_TARGET_2D)) &&")
    text = replace_once(text,
        "    if ((slot->t.d.target == NVN_TEXTURE_TARGET_2D_ARRAY) != !!(type & 0x100)) return 0;",
        "    int array = slot->t.d.target == NVN_TEXTURE_TARGET_2D_ARRAY;\n"
        "    int array_view = (type & 0x100) != 0;\n"
        "    if (array != array_view && !(slot->cpu_sample_astc_policy && array)) return 0;\n"
        "    if (array_view && slot->has_view && slot->v.set_target &&\n"
        "        slot->v.target != NVN_TEXTURE_TARGET_2D_ARRAY) return 0;")
    text = replace_once(text,
        "void vk_cpu_sample_note_converted_locked(int id, const VkTexImage *selected, VkImage image, VkImageView view) {",
        "void vk_cpu_sample_note_converted_locked(int id, const VkTexImage *selected, VkImage image, VkImageView view,\n"
        "                                         VkImageViewType selected_type, const view_t *view_desc) {")
    return replace_once(text,
        "    if (reported[window][retained] >= 4) return;",
        """    static int layered_observer;
    if (!layered_observer) layered_observer = rt_knob("CONVERTED_LAYER_OBS", "0") ? 2 : 1;
    if (layered_observer == 2 && selected->layers > 1 && slot->t.L.size > MATERIAL_SNAPSHOT_LIMIT) {
        enum { SAMPLES_PER_WINDOW = 4 };
        static struct { uint64_t registration; VkImageViewType type; } layers[16][SAMPLES_PER_WINDOW];
        static uint8_t layer_count[16];
        unsigned count = layer_count[window];
        uint64_t registration = sinfo[id] >> 16;
        unsigned index = 0;
        while (index < count && (layers[window][index].registration != registration ||
                                 layers[window][index].type != selected_type)) index++;
        if (index == count && count < SAMPLES_PER_WINDOW) {
            layers[window][count].registration = registration;
            layers[window][count].type = selected_type;
            layer_count[window]++;
            rt_log("resource-core converted-layer selected frame=%llu scene=%llu ordinal=%llu registration=%llu "
                   "nvn_format=%d format=%u target=%u view_type=%u image_view_type=%u width=%u height=%u "
                   "depth=%u layers=%u mips=%u skip=%u bytes=%llu retained=%d image=%#llx view=%#llx "
                   "authored_view_base=%u authored_view_levels=%u authored_view_layer=%u authored_view_layers=%u",
                (unsigned long long)frame, (unsigned long long)position.scene, (unsigned long long)position.ordinal,
                (unsigned long long)registration, format, selected->format, slot->t.d.target, selected_type,
                selected->view_type, selected->width, selected->height, slot->t.d.depth, selected->layers,
                selected->levels, selected->skip, (unsigned long long)slot->t.L.size, retained,
                (unsigned long long)(uintptr_t)image, (unsigned long long)(uintptr_t)view,
                view_desc && view_desc->set_levels ? view_desc->base_level : 0,
                view_desc && view_desc->set_levels ? view_desc->nlevels : 0,
                view_desc && view_desc->set_layers ? view_desc->min_layer : 0,
                view_desc && view_desc->set_layers ? view_desc->nlayers : 0);
        }
    }
    if (reported[window][retained] >= 4) return;""")


def material_source(text):
    text = replace_once(text, "static int material_astc_representation(", """static int material_astc_shape(const tex_t *recipe, const VkTexImage *image) {
    int array = recipe->d.target == NVN_TEXTURE_TARGET_2D_ARRAY;
    if (!array && recipe->d.target != NVN_TEXTURE_TARGET_2D) return 0;
    return image->type == VK_IMAGE_TYPE_2D && image->depth == 1 && image->samples == 1 && !image->skip &&
        image->layers == recipe->L.layers && image->view_type == (array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D) &&
        (array ? image->layers > 1 && image->layers == recipe->d.depth : image->layers == 1 && recipe->d.depth <= 1);
}

static int material_astc_representation(""")
    text = replace_once(text,
        "        image->layers == 1 && image->samples == 1 && !image->skip && image->view_type == VK_IMAGE_VIEW_TYPE_2D &&\n"
        "        source->recipe.d.target == NVN_TEXTURE_TARGET_2D;",
        "        image->layers == expected.layers && material_astc_shape(&source->recipe, image);")
    return replace_once(text,
        "if (e->t.d.target == NVN_TEXTURE_TARGET_2D && e->pub.layers == 1 && !e->pub.skip)",
        "if (material_astc_shape(&p->recipe, &p->representation))")


def draw_receipts(text):
    text = replace_once(text,
        "    read.view_layers = read.layers - read.view_layer;",
        "    read.view_layers = binding->res->type & 0x100 ? read.layers - read.view_layer : 1;")
    text = replace_once(text, "    enum { SINGLE_BLOCK, SINGLE_MIP, MULTI_MIP, ARRAY, ASTC_BC3, ASTC_BC1, CLASSES, PATHS = 3 };",
        "    enum { SINGLE_BLOCK, SINGLE_MIP, MULTI_MIP, ARRAY, ASTC_BC3, ASTC_BC1,\n"
        "           ASTC_ARRAY_BC3, ASTC_ARRAY_BC1, CLASSES, PATHS = 3 };")
    text = replace_once(text,
        '"single-block", "native-single-mip", "native-multi-mip", "native-array", "converted-astc", "converted-astc"',
        '"single-block", "native-single-mip", "native-multi-mip", "native-array", "converted-astc", "converted-astc",\n'
        '        "converted-astc-array", "converted-astc-array"')
    return replace_once(text,
        "        unsigned c = read->conversion == 1 ? ASTC_BC3 : read->conversion == 2 ? ASTC_BC1 :\n"
        "            read->layers > 1 ? ARRAY : read->exact_block ? SINGLE_BLOCK : read->levels == 1 ? SINGLE_MIP : MULTI_MIP;",
        "        unsigned c;\n"
        "        if (read->conversion == 1) c = read->layers > 1 ? ASTC_ARRAY_BC3 : ASTC_BC3;\n"
        "        else if (read->conversion == 2) c = read->layers > 1 ? ASTC_ARRAY_BC1 : ASTC_BC1;\n"
        "        else c = read->layers > 1 ? ARRAY : read->exact_block ? SINGLE_BLOCK :\n"
        "                 read->levels == 1 ? SINGLE_MIP : MULTI_MIP;")


TRANSFORMS = {
    "vk_cpu_sample_source.inc": sample_source,
    "vk_texture_content.h": material_source,
    "vk_cpu_sample_draw.inc": draw_receipts,
    "vk_cpu_sample.h": lambda text: replace_once(text,
        "void vk_cpu_sample_note_converted_locked(int slot, const VkTexImage *, VkImage, VkImageView);",
        "void vk_cpu_sample_note_converted_locked(int slot, const VkTexImage *, VkImage, VkImageView, VkImageViewType,\n"
        "                                         const view_t *);"),
    "vk_exec_draw.c": lambda text: replace_once(text,
        "            vk_cpu_sample_note_converted_locked(NVN_HANDLE_TEX(h), img, *image, view);",
        "            vk_cpu_sample_note_converted_locked(NVN_HANDLE_TEX(h), img, *image, view, res_view_type(r->type), hv ? &v : NULL);"),
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent_runtime", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    records = {}
    runtime = args.output / "runtime"
    runtime.mkdir(parents=True, exist_ok=True)
    for name, transform in sorted(TRANSFORMS.items()):
        source = (args.parent_runtime / name).read_bytes()
        candidate = transform(source.decode("utf-8")).encode("utf-8")
        assert candidate != source
        (runtime / name).write_bytes(candidate)
        records[f"runtime/{name}"] = {"parent": digest(source), "candidate": digest(candidate)}
    manifest = {"files": records, "rebuild_units": ["vk_exec_draw.c", "vk_texture.c"]}
    (args.output / "composition-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
