"""Keep the exact resident version when host pressure releases a striped restore payload."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
from runpy import run_path

edit = run_path(str(Path(__file__).with_name("compose.py")))["edit"]


def material(text):
    text = edit(text, "    uint8_t astc_policy;\n    uint32_t restore_readers;",
                     "    uint8_t astc_policy, segmented;\n    uint32_t restore_readers;")
    text = edit(text, "(!source->bytes && !source->stripes)", "(!source->bytes && !source->segmented)")
    text = edit(text, "static uint64_t content_provider_free(TextureMaterial *m) {",
        """static int content_provider_can_restore(const MaterialSource *p) {
    return p && (p->bytes || p->stripes);
}

static uint64_t content_provider_free(TextureMaterial *m) {""")
    text = edit(text, "        if (!m || !m->provider || !m->resident.image) continue;",
                     "        if (!m || !content_provider_can_restore(m->provider) || !m->resident.image) continue;")
    text = edit(text, "        const MaterialSource *provider = m->provider;",
                     "        MaterialSource *provider = m->provider;")
    text = edit(text, "        freed += content_provider_free(m);",
        """        // A resident striped representation owns this recipe and exact input independently of its
        // optional restore payload. Keep them for future clean reads and free the actual host allocations.
        if (provider->segmented) {
            uint64_t released = texture_layer_source_free(provider->stripes);
            provider->stripes = NULL;
            freed += released;
            static int observe = -1;
            static unsigned reports;
            if (observe < 0) observe = rt_knob("STRIPED_RESIDENCY_OBS", "0") != 0;
            if (observe && reports < 16) {
                reports++;
                rt_log("resource-core converted-array payload-released frame=%llu material=%llu payload=%llu "
                       "image=%#llx raw_bytes=%llu released=%llu format=%u layers=%u mips=%u",
                    (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED),
                    (unsigned long long)m->id, (unsigned long long)m->input.payload,
                    (unsigned long long)(uintptr_t)m->resident.image, (unsigned long long)provider->size,
                    (unsigned long long)released, provider->representation.format, provider->representation.layers,
                    provider->representation.levels);
            }
        } else freed += content_provider_free(m);""")
    text = edit(text, "    if (!m->provider || !m->ready || (!live && m->live_refs) || m->resident.last_use_epoch == submit_epoch) return 0;",
        """    if (!content_provider_can_restore(m->provider) || !m->ready ||
        (!live && m->live_refs) || m->resident.last_use_epoch == submit_epoch) return 0;""")
    text = edit(text, "                .budget = e->source_budget, .recipe = e->t, .representation = e->pub, .format = e->f,",
        """                .segmented = e->source_layers != NULL, .budget = e->source_budget, .recipe = e->t,
                .representation = e->pub, .format = e->f,""")
    text = edit(text, "    const ImgKey *k = &m->key;\n    VkImageCreateInfo ci =",
        """    // A metadata-only provider records which bytes the existing instance holds.
    // Reconstructing a detached instance needs the retained original data.
    if (!content_provider_can_restore(p)) return 0;
    const ImgKey *k = &m->key;
    VkImageCreateInfo ci =""")
    return text


def sample(text):
    return edit(text, "material->resident.image && (entry->pub.image || !provider->stripes) ? NULL : &provider->version;",
                     "material->resident.image && (entry->pub.image || !provider->segmented) ? NULL : &provider->version;")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent_runtime", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    runtime = args.output / "runtime"
    runtime.mkdir(parents=True, exist_ok=True)
    files = {}
    for name, transform in (("vk_texture_content.h", material), ("vk_cpu_sample_source.inc", sample)):
        raw = (args.parent_runtime / name).read_bytes()
        result = transform(raw.decode("utf-8")).encode("utf-8")
        (runtime / name).write_bytes(result)
        files[f"runtime/{name}"] = {"parent": sha256(raw).hexdigest(), "candidate": sha256(result).hexdigest()}
    (args.output / "composition-manifest.json").write_text(
        json.dumps({"files": files, "rebuild_units": ["vk_texture.c"]}, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
