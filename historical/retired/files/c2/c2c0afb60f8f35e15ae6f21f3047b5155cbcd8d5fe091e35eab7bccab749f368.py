"""Describe the actual memory bound to an emitted linear Vulkan destination."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-native-physical-guards-on-segments"
PARENT_SHA = "cd640c645d8354be1535a5b135c77ca2d54cdbf387c2b7a645a17216f73b9e83"


def once(text, before, after):
    assert text.count(before) == 1, before
    return text.replace(before, after, 1)


def header(text):
    return once(text, "const VkGpaNativeFootprint *vk_gpa_write_footprint(const VkGpaWriteScope *);",
        """const VkGpaNativeFootprint *vk_gpa_write_footprint(const VkGpaWriteScope *);
// The selected span is already held for this actual Vulkan command.
int vk_mem_physical_buffer_write(const VkMemSpan *, uint64_t bytes, VkGpaNativeRange *);
const VkGpaNativeFootprint *vk_gpa_footprint_from_buffer(VkGpaNativeRange);""")


def memory(text):
    return once(text, '#include "vk_regular_device_readback.inc"', '''#include "vk_regular_device_readback.inc"

int vk_mem_physical_buffer_write(const VkMemSpan *span, uint64_t bytes, VkGpaNativeRange *out) {
    if (!span || !out || !span->buffer || !bytes || bytes > span->avail || bytes > UINT64_MAX - span->offset)
        return 0;
    if (span->alloc && span->alloc_offset == span->offset) {
        VmaAllocationInfo binding;
        vmaGetAllocationInfo(vk_ctx()->vma, span->alloc, &binding);
        if (!binding.deviceMemory || span->offset > binding.size || bytes > binding.size - span->offset ||
            span->offset + bytes > UINT64_MAX - binding.offset) return 0;
        *out = (VkGpaNativeRange){binding.deviceMemory, binding.offset + span->offset, bytes, 0};
        return 1;
    }
    if (span->alloc || !span->pool) return 0;
    plat_mutex_lock_shared(&pool_lock);
    const PoolRec *pool = span->pool;
    // A true direct external import has no mirror or shadow writeback on this carrier.
    const int direct = pool->kind == POOL_IMPORT && !pool->smap && !pool->salloc && pool->mem &&
        pool->import_hi > pool->import_lo &&
        span->buffer == pool->buf && span->offset + bytes <= pool->import_hi - pool->import_lo;
    if (direct) *out = (VkGpaNativeRange){pool->mem, span->offset, bytes, 1};
    plat_mutex_unlock_shared(&pool_lock);
    return direct;
}''')


def footprint(text):
    start = text.index("    const uint64_t bytes = sizeof(VkGpaNativeFootprint)")
    finish = text.index("    uint32_t scanned;", start)
    allocation = text[start:finish]
    allocation = once(allocation, '''    *proof = (VkGpaNativeFootprint){.generation = G.topology, .refs = 1, .charge = charge,
                                    .capacity = capacity, .effect_count = scope->effect_count};''',
        '''    *proof = (VkGpaNativeFootprint){.refs = 1, .charge = charge, .capacity = capacity};''')
    allocation = once(allocation, '''    const uint64_t bytes = sizeof(VkGpaNativeFootprint) + (uint64_t)capacity * sizeof(VkGpaNativeRange) + inputs;
    if (bytes > SIZE_MAX) return NULL;''',
        '''    const uint64_t header = sizeof(VkGpaNativeFootprint) + (uint64_t)capacity * sizeof(VkGpaNativeRange);
    if (header > SIZE_MAX || inputs > SIZE_MAX - header) return NULL;
    const uint64_t bytes = header + inputs;''')
    text = text[:start] + '''    VkGpaNativeFootprint *proof = footprint_allocate(capacity, inputs);
    if (!proof) return NULL;
    proof->generation = G.topology;
    proof->effect_count = scope->effect_count;
''' + text[finish:]
    anchor = "static VkGpaNativeFootprint *gpa_footprint_build("
    return once(text, anchor, '''static VkGpaNativeFootprint *footprint_allocate(uint32_t capacity, uint64_t inputs) {
''' + allocation + '''    return proof;
}

const VkGpaNativeFootprint *vk_gpa_footprint_from_buffer(VkGpaNativeRange range) {
    if (!range.memory || !range.size || range.size > UINT64_MAX - range.offset) return NULL;
    VkGpaNativeFootprint *proof = footprint_allocate(1, 0);
    if (!proof) return NULL;
    proof->count = 1;
    proof->external = !!range.external;
    proof->ranges[0] = range;
    return proof;
}

''' + anchor)


def digest(raw):
    return sha256(raw).hexdigest()


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("dest", type=Path)
    args = parser.parse_args()
    out = args.dest.resolve()
    assert out.parent == HERE
    proof = json.loads((PARENT / "verified-build.json").read_bytes())
    manifest = (PARENT / "input-manifest.json").read_bytes()
    archive = PARENT / "source-overlay.zip"
    assert proof["sha256"] == PARENT_SHA and digest(manifest) == proof["input_manifest_sha256"]
    assert digest(archive.read_bytes()) == proof["archive_sha256"]
    pins = json.loads(manifest)["effective_source_inputs"]
    changes = {}
    with ZipFile(archive) as source:
        for name, transform in {"vk_gpa.h": header, "vk_memory.c": memory, "vk_gpa_native_footprint.inc": footprint}.items():
            member = "runtime/" + name
            raw = source.read(member)
            assert digest(raw) == pins[member]
            result = transform(raw.decode().replace("\r\n", "\n")).encode()
            path = out / member
            path.parent.mkdir(parents=True, exist_ok=True)
            if path.exists():
                assert path.read_bytes() == result
            else:
                path.write_bytes(result)
            changes[member] = {"parent": pins[member], "candidate": digest(result)}
    (out / "composition-manifest.json").write_text(json.dumps({"parent_exe_sha256": PARENT_SHA, "files": changes},
                                                                indent=2) + "\n", encoding="utf-8")
    print(out)


if __name__ == "__main__":
    main()
