"""Materialize the pinned WIP27 address-visit cache overlay."""

import hashlib
from pathlib import Path


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[2]
OUT = HERE / "source/runtime"
SAMPLE = MATCH / "ordered-draw/source/runtime/texture_table_sample.inc"
WATCH = MATCH / "root-reuse/source/runtime/texture_table_watch.h"
BASE_SHA = {
    SAMPLE: "5db841279ca96bce8e593f0ea95551e8c50d8532788f63ba6a2392cc382a95ea",
    WATCH: "ce34f4a03cc50895ed74f16002eee148562d05dc588f0529335c788583b41c1f",
}


def once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"Expected one pinned anchor: {old[:120]!r}")
    return text.replace(old, new, 1)


def sample_variant(text):
    text = once(text, "// Only filters address notifications.", '#include "texture_address_visit_cache.inc"\n\n'
                "// Only filters address notifications.")
    boundary = "    TexSlot slot = {.t = selected->descriptor, .used = 1, .finalized = selected->finalized != 0};"
    text = once(text, boundary, """    if (batch && batch == texture_address_cache.batch &&
        texture_address_cache_find(batch, selected, selection, resolved, image, held, refreshed_serial)) {
        named_table_touch_native(batch->resident);
        ++batch->shared;
        if (route_cadence_on) {
            ++texture_table_address_census.shared_proofs;
            texture_table_address_census.shared_serials += refreshed_serial && *refreshed_serial;
        }
        return 1;
    }
""" + boundary)
    return once(text, "    if (batch) *batch = (VkTextureTableAddressBatch){.descriptor = &selected->descriptor, .resident = entry,",
                """    if (batch && batch == texture_address_cache.batch && batch->descriptor)
        texture_address_cache_remember(batch);
    if (batch) *batch = (VkTextureTableAddressBatch){.descriptor = &selected->descriptor, .resident = entry,""")


def watch_variant(text):
    text = once(text, "static void texture_table_watch_address(uint64_t address, void *opaque) {",
        """int vk_texture_table_address_cache_begin(VkTextureTableAddressBatch *);
void vk_texture_table_address_cache_end(VkTextureTableAddressBatch *);

static void texture_table_watch_address(uint64_t address, void *opaque) {""")
    return once(text,
        """        if (watch->address_grouped) watch->address_grouped(address, &batch);
        fresh_deps_mark_start_if(watch->ranges, address, watch->address_affected, &batch);""",
        """        if (watch->address_grouped) watch->address_grouped(address, &batch);
        const int cache = !watch->address_grouped && vk_texture_table_address_cache_begin(&batch);
        fresh_deps_mark_start_if(watch->ranges, address, watch->address_affected, &batch);
        if (cache) vk_texture_table_address_cache_end(&batch);""")


def prepare():
    OUT.mkdir(parents=True, exist_ok=True)
    for path, variant in ((SAMPLE, sample_variant), (WATCH, watch_variant)):
        before = path.read_bytes()
        if hashlib.sha256(before).hexdigest() != BASE_SHA[path]:
            raise ValueError(f"Unexpected baseline {path}")
        result = variant(before.decode("utf-8").replace("\r\n", "\n"))
        (OUT / path.name).write_text(result, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    prepare()
