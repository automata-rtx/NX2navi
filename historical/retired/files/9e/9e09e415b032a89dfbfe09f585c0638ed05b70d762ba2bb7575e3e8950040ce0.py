"""Compose the striped converted array provider over the accepted runtime."""
import argparse
import hashlib
import json
from pathlib import Path


def edit(text, old, new, count=1):
    actual = text.count(old)
    if actual != count:
        raise ValueError(f"expected {count} anchors, found {actual}: {old!r}")
    return text.replace(old, new)


def texture(text):
    text = edit(text, "    uint8_t *source_copy;", "    TextureLayerSource *source_layers;\n"
                "    const TextureSourceObservation *source_layer_delta;\n    uint8_t *source_copy;")
    # The incomplete declaration must precede Tex.
    anchor = "    TextureLayerSource *source_layers;"
    start = text.rindex("typedef struct Tex", 0, text.index(anchor))
    text = text[:start] + "typedef struct TextureLayerSource TextureLayerSource;\n\n" + text[start:]
    text = edit(text, "if (e->source_copy && source_stamp_equal", "if (content_source_present(e) && source_stamp_equal")
    # source_commit precedes the content implementation.
    text = edit(text, "static int source_spans_init(Tex *e);",
                "static int source_spans_init(Tex *e);\n"
                "static int content_source_present(const Tex *e) { return e->source_copy || e->source_layers; }")
    text = edit(text, "static int source_spans_init(Tex *e) {",
                'static uint8_t material_astc_policy(const TexVkFormat *);\n'
                'static int content_layers_observe(const Tex *, TextureSourceObservation *);\n'
                '#include "vk_texture_layer_source.h"\n\nstatic int source_spans_init(Tex *e) {')
    text = edit(text,
        """    // A new clean observation cannot bless an older CPU certificate after a GPU writer has intervened. Some
    // direct GPU stores never set Windows CPU write-watch bits; their registry revision is the only dirty evidence.
    if (prior && !texture_authority_same(&prior_authority, &authority)) prior = NULL;""",
        """    // Device writes need not appear in the page tracker. An exact layered source can refine a changed
    // whole-array revision only when it also verifies each candidate clean stripe's registry certificate.
    int changed_authority = prior && !texture_authority_same(&prior_authority, &authority);
    int refine_layers = changed_authority && cpu_sample_observing && e->material && e->material->provider;
    if (changed_authority && !refine_layers) prior = NULL;""")
    text = edit(text, "                                            e->source_spans, e->source_count, out);",
                """                                            e->source_spans, e->source_count, out);
    if (refine_layers && state != TEX_SOURCE_UNKNOWN) {
        int refined = content_layers_observe(e, out);
        if (refined != TEX_SOURCE_CLEAN) state = refined;
    }""")
    text = edit(text, "        e->pub.layers > TEXTURE_SOURCE_MAX_SPANS / e->pub.levels || nvn_gpu_only(e->pub.addr) ||",
                "        nvn_gpu_only(e->pub.addr) ||")
    text = edit(text, "    uint32_t count = e->pub.levels * e->pub.layers;\n    TextureSourceSpan spans[TEXTURE_SOURCE_MAX_SPANS];\n"
                "    if (nvn_tex_is_linear(d)) {",
                """    TextureLayerPlan stripes;
    int segmented = material_astc_policy(&e->f) && texture_layer_plan(t, &stripes);
    if (!segmented && e->pub.layers > TEXTURE_SOURCE_MAX_SPANS / e->pub.levels) return 0;
    uint32_t count = segmented ? stripes.count : e->pub.levels * e->pub.layers;
    TextureSourceSpan spans[TEXTURE_SOURCE_MAX_SPANS];
    if (segmented) {
        for (uint32_t i = 0; i < count; i++) spans[i] = texture_layer_span(&stripes, i);
    } else if (nvn_tex_is_linear(d)) {""")
    text = edit(text, "static void upload_mode(Tex *e,",
                '#include "vk_texture_layer_upload.h"\n\nstatic void upload_mode(Tex *e,')
    text = edit(text, "material_ledger.provider_bytes / 1048576.0, material_stats.provider_dropped / 1048576.0,",
                "(material_ledger.provider_bytes + layer_snapshot_bytes) / 1048576.0,\n"
                "               material_stats.provider_dropped / 1048576.0,")
    text = edit(text, "    if (e->material && vk_exec_turn_due()) { tex_deferred = 1; return; }\n"
                "    TextureSourceObservation observation = {0};",
                """    if (e->material && vk_exec_turn_due()) { tex_deferred = 1; return; }
    if (e->source_layers) {
        texture_layer_upload(e, refusal);
        return;
    }
    TextureSourceObservation observation = {0};""")
    return text


def material(text):
    text = edit(text, "enum { MATERIAL_SLOTS = 8192, MATERIAL_LEVELS = 32, MATERIAL_RECLAIM_SCAN = 512 };\n"
                "#define MATERIAL_SNAPSHOT_LIMIT (UINT64_C(32) << 20)",
                "enum { MATERIAL_SLOTS = 8192, MATERIAL_RECLAIM_SCAN = 512 };")
    text = edit(text, "static uint64_t material_snapshot_bytes, source_capture_next;",
                "static uint64_t source_capture_next;")
    text = edit(text, "    uint8_t *bytes;\n    uint64_t size;", "    uint8_t *bytes;\n    TextureLayerSource *stripes;\n    uint64_t size;")
    text = edit(text, "} MaterialSource;",
                """} MaterialSource;

static int content_layers_observe(const Tex *e, TextureSourceObservation *observation) {
    const MaterialSource *provider = e->material->provider;
    const TextureLayerSource *source = provider->stripes;
    if (!source || source->count != e->source_count) {
        texture_source_all_dirty(observation, e->source_count);
        return TEX_SOURCE_UNKNOWN;
    }
    int state = TEX_SOURCE_CLEAN;
    RcRegistry *registry = rc_registry_runtime();
    for (uint32_t i = 0; i < source->count; i++) {
        if (!texture_source_span_dirty(observation, i) &&
            !rc_registry_content_current(registry, &source->stripes[i]->authority)) {
            observation->dirty[i >> 6] |= UINT64_C(1) << (i & 63);
            state = TEX_SOURCE_DIRTY;
        }
    }
    return state;
}""")
    text = edit(text, "!source->bytes || source->recipe.mem != source->bytes ||",
                "(!source->bytes && !source->stripes) || source->recipe.mem != source->bytes ||")
    text = edit(text, "static void content_provider_free(TextureMaterial *m) {",
                "static uint64_t content_provider_free(TextureMaterial *m) {")
    text = edit(text,
        """    if (!p) return;
    assert(material_snapshot_bytes >= p->size && material_ledger.provider_bytes >= p->size);
    material_snapshot_bytes -= p->size;
    material_ledger.provider_bytes -= p->size;
    resource_core_budget_retire(&p->budget);
    free(p->bytes);
    resource_core_budget_destroyed(&p->budget);
    free(p); m->provider = NULL;""",
        """    if (!p) return 0;
    uint64_t freed = texture_layer_source_free(p->stripes);
    if (p->bytes) {
        assert(material_snapshot_bytes >= p->size && material_ledger.provider_bytes >= p->size);
        material_snapshot_bytes -= p->size;
        material_ledger.provider_bytes -= p->size;
        resource_core_budget_retire(&p->budget);
        free(p->bytes);
        resource_core_budget_destroyed(&p->budget);
        freed += p->size;
    }
    free(p); m->provider = NULL;
    return freed;""")
    text = edit(text,
        """        if (rc_lifetime_recovery_set(&m->lifetime, m->lifetime.id, RC_LIFETIME_RECOVERY_CURRENT_SOURCE) != RC_LIFETIME_OK)
            continue;
        const MaterialSource *provider = m->provider;
        if (provider->restore_readers) continue;
        freed += provider->size;
        content_provider_free(m);""",
        """        const MaterialSource *provider = m->provider;
        if (provider->restore_readers ||
            rc_lifetime_recovery_set(&m->lifetime, m->lifetime.id, RC_LIFETIME_RECOVERY_CURRENT_SOURCE) != RC_LIFETIME_OK)
            continue;
        freed += content_provider_free(m);""")
    text = edit(text, "static void content_source_discard(Tex *e) {",
                """static void content_source_discard(Tex *e) {
    if (!e->source_borrowed) texture_layer_source_free(e->source_layers);
    e->source_layers = NULL;
    e->source_layer_delta = NULL;""")
    text = edit(text, "static int content_image_eligible(const Tex *e) {",
                "static int content_image_eligible(const Tex *e) {\n    TextureLayerPlan stripes;")
    text = edit(text, "        !e->t.L.size || e->t.L.size > MATERIAL_SNAPSHOT_LIMIT ||",
                """        !e->t.L.size ||
        (e->t.L.size > MATERIAL_SNAPSHOT_LIMIT &&
         (!material_astc_policy(&e->f) || !texture_layer_plan(&e->t, &stripes))) ||""")
    # The legacy optional lookup still uses its bounded contiguous snapshots. Exact segmented
    # reads carry their independent immutable source version and use the usual restore path.
    text = edit(text, "    if (!content_image_eligible(e) || !source_spans_init(e)) return 0;",
                """    TextureLayerPlan stripes;
    if ((e->f.astc_bc && texture_layer_plan(&e->t, &stripes)) ||
        !content_image_eligible(e) || !source_spans_init(e)) return 0;""")
    text = edit(text, "    int exact = e->source_copy && e->source_copy_version.id",
                "    int exact = content_source_present(e) && e->source_copy_version.id")
    text = edit(text, "    if (!m->provider && e->source_copy && !e->source_borrowed) {",
                "    if (!m->provider && content_source_present(e) && !e->source_borrowed) {")
    text = edit(text, "*p = (MaterialSource){.bytes = e->source_copy, .size = e->source_copy_size,",
                "*p = (MaterialSource){.bytes = e->source_copy, .stripes = e->source_layers, .size = e->source_copy_size,")
    text = edit(text, "            e->source_copy = NULL; e->source_copy_size = 0;",
                "            e->source_layers = NULL; e->source_layer_delta = NULL;\n"
                "            e->source_copy = NULL; e->source_copy_size = 0;")
    text = edit(text, "            material_ledger.provider_bytes += p->size;",
                "            if (p->bytes) material_ledger.provider_bytes += p->size;")
    text = edit(text, "(e->source_copy ? e->source_copy_authority : e->source_authority)",
                "(content_source_present(e) ? e->source_copy_authority : e->source_authority)")
    text = edit(text, "    e->source_copy = p->bytes; e->source_copy_size = p->size; e->source_recipe = &p->recipe;",
                "    e->source_layers = p->stripes;\n    e->source_copy = p->bytes; e->source_copy_size = p->size; e->source_recipe = &p->recipe;")
    text = edit(text, "static int content_write_begin_mode(Tex *e, int preserve, VkConversionRefusal *refusal) {",
                "static int content_write_begin_selected(Tex *e, int preserve, VkConversionRefusal *refusal,\n"
                "                                        const TextureSourceObservation *delta) {")
    text = edit(text,
        """        for (uint32_t lv = 0; lv < k->levels; lv++) {
            VkImageSubresourceLayers sub = {e->pub.aspect, lv, 0, k->layers};
            copies[lv] = (VkImageCopy){.srcSubresource = sub, .dstSubresource = sub,
                .extent = {mip(k->w, lv), mip(k->h, lv), mip(k->d, lv)}};
        }
        barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        vkCmdCopyImage(cb, source.image, VK_IMAGE_LAYOUT_GENERAL, image, VK_IMAGE_LAYOUT_GENERAL, k->levels, copies);""",
        """        barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        uint32_t group = delta ? e->source_layers->layers_per_stripe : k->layers;
        uint32_t first = 0;
        while (first < k->layers) {
            if (delta && texture_source_span_dirty(delta, first / group)) {
                first += umin(group, k->layers - first);
                continue;
            }
            uint32_t end = first + umin(group, k->layers - first);
            while (end < k->layers && !texture_source_span_dirty(delta, end / group))
                end += umin(group, k->layers - end);
            for (uint32_t lv = 0; lv < k->levels; lv++) {
                VkImageSubresourceLayers sub = {e->pub.aspect, lv, first, end - first};
                copies[lv] = (VkImageCopy){.srcSubresource = sub, .dstSubresource = sub,
                    .extent = {mip(k->w, lv), mip(k->h, lv), mip(k->d, lv)}};
            }
            vkCmdCopyImage(cb, source.image, VK_IMAGE_LAYOUT_GENERAL, image, VK_IMAGE_LAYOUT_GENERAL, k->levels, copies);
            first = end;
        }""")
    text = edit(text, "static int content_write_begin(Tex *e, int preserve) {",
                """static int content_write_begin_mode(Tex *e, int preserve, VkConversionRefusal *refusal) {
    return content_write_begin_selected(e, preserve, refusal, NULL);
}

static int content_write_begin(Tex *e, int preserve) {""")
    return text


def sample(text):
    text = edit(text, " || t->L.size > MATERIAL_SNAPSHOT_LIMIT", "")
    text = edit(text, "        levels > MATERIAL_LEVELS || layers > TEXTURE_SOURCE_MAX_SPANS / levels ||",
                "        levels > MATERIAL_LEVELS ||")
    text = edit(text, "    } else if (native.vk != native.ideal || native.astc_bw) return 0;\n"
                "    return !view ||",
                """    } else if (native.vk != native.ideal || native.astc_bw) return 0;
    TextureLayerPlan stripes;
    if ((t->L.size > MATERIAL_SNAPSHOT_LIMIT || layers > TEXTURE_SOURCE_MAX_SPANS / levels) &&
        (!*astc_policy || !texture_layer_plan(t, &stripes))) return 0;
    return !view ||""")
    text = edit(text, '#include "vk_converted_retry.inc"',
                '#include "vk_converted_retry.inc"\n#include "vk_texture_layer_capture.h"')
    text = edit(text, "        material->resident.image ? NULL : &provider->version;",
                "        material->resident.image && (entry->pub.image || !provider->stripes) ? NULL : &provider->version;")
    text = edit(text, "    read->layers = slot->t.L.layers;",
                "    read->layers = slot->t.L.layers;\n"
                "    TextureLayerPlan stripes;\n"
                "    read->segmented = read->astc_policy && texture_layer_plan(&slot->t, &stripes);")
    text = edit(text, "    if (slot->t.d.format == NVN_FORMAT_RGTC1_UNORM && slot->t.d.width == 1 && slot->t.d.height == 1) {",
                """    TextureLayerPlan stripes;
    int large_array = slot->t.d.format >= NVN_FORMAT_RGBA_ASTC_4x4 &&
        slot->t.d.format <= NVN_FORMAT_RGBA_ASTC_12x12_SRGB && texture_layer_plan(&slot->t, &stripes);
    if (large_array) {
        VkCpuSampleRead probe = {.position = vk_exec_resource_position(), .address = (uintptr_t)slot->t.mem,
            .size = slot->t.L.size, .serial = slot->t.serial, .mapping = slot->cpu_sample_mapping, .slot = id,
            .nvn_format = slot->t.d.format, .levels = slot->t.d.levels, .layers = slot->t.L.layers, .segmented = 1};
        cpu_sample_reason(&probe, CPU_SAMPLE_INELIGIBLE_REGISTRATION, RC_REGISTRY_INVALID);
    }
    if (slot->t.d.format == NVN_FORMAT_RGTC1_UNORM && slot->t.d.width == 1 && slot->t.d.height == 1) {""")
    text = edit(text,
        """        if (!cpu_sample_upload(&entry, &frozen, read, &observation, read->exact_block ? captured : NULL, &authority))
            goto unavailable;""",
        """        int uploaded = read->segmented ?
            cpu_sample_layer_upload(&entry, &frozen, read, &observation, &authority, &stripes,
                provider && provider->stripes ? entry->material->provider : NULL) :
            cpu_sample_upload(&entry, &frozen, read, &observation, read->exact_block ? captured : NULL, &authority);
        if (!uploaded) goto unavailable;""")
    text = edit(text, "static uint8_t counts[5][CPU_SAMPLE_REASON_COUNT]", "static uint8_t counts[6][CPU_SAMPLE_REASON_COUNT]")
    text = edit(text, "unsigned sample_class = read->astc_policy ?",
                "unsigned sample_class = read->segmented ? 5 : read->astc_policy ?")
    return text


def retry(text):
    text = edit(text, "    frozen->source_copy = entry->source_copy;",
                "    frozen->source_layers = entry->source_layers;\n    frozen->source_copy = entry->source_copy;")
    text = edit(text, "    entry->source_copy = NULL;",
                "    entry->source_layers = NULL;\n    entry->source_copy = NULL;")
    return edit(text, "if (!frozen->source_copy || refusal->result == VK_SUCCESS)",
                "if (!content_source_present(frozen) || refusal->result == VK_SUCCESS)")


def draw(text):
    text = edit(text, "ASTC_ARRAY_BC3, ASTC_ARRAY_BC1, CLASSES, PATHS = 3",
                "ASTC_ARRAY_BC3, ASTC_ARRAY_BC1, ASTC_SEGMENTS_BC3, ASTC_SEGMENTS_BC1, CLASSES, PATHS = 3")
    text = edit(text, '"converted-astc-array", "converted-astc-array"',
                '"converted-astc-array", "converted-astc-array", "converted-astc-stripes", "converted-astc-stripes"')
    text = edit(text, "        if (read->conversion == 1) c =",
                "        if (read->segmented) c = read->conversion == 2 ? ASTC_SEGMENTS_BC1 : ASTC_SEGMENTS_BC3;\n"
                "        else if (read->conversion == 1) c =")
    return text


def declaration(text):
    return edit(text, "    uint8_t astc_policy", "    uint8_t segmented;\n    uint8_t astc_policy")


TRANSFORMS = {
    "vk_texture.c": texture,
    "vk_texture_content.h": material,
    "vk_cpu_sample_source.inc": sample,
    "vk_converted_retry.inc": retry,
    "vk_cpu_sample_draw.inc": draw,
    "vk_cpu_sample.h": declaration,
}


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
        output = transform(source.decode("utf-8")).encode("utf-8")
        (runtime / name).write_bytes(output)
        records[f"runtime/{name}"] = {
            "parent": hashlib.sha256(source).hexdigest(),
            "candidate": hashlib.sha256(output).hexdigest(),
        }
    for path in (Path(__file__).parent / "lane" / "runtime").glob("vk_texture_layer_*.h"):
        output = path.read_bytes()
        dest = runtime / path.name
        if path.resolve() != dest.resolve():
            dest.write_bytes(output)
        records[f"runtime/{path.name}"] = {"candidate": hashlib.sha256(output).hexdigest()}
    (args.output / "composition-manifest.json").write_text(
        json.dumps({"files": records, "rebuild_units": ["vk_texture.c", "vk_exec_draw.c"]}, indent=2) + "\n",
        encoding="utf-8")


if __name__ == "__main__":
    main()
