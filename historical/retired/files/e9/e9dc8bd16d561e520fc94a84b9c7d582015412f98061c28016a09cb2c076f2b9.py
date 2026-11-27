"""Capture immutable native physical buffer and image footprints from selected Vulkan carriers."""
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / "resource-core-hybrid-native-physical-guards-on-segments-buffer-output"
PARENT_SHA = "9278dd81d80b2a587993485a0df0884a7ced33e760beea71c6925b820019e67c"


def once(text, before, after):
    assert text.count(before) == 1, before
    return text.replace(before, after, 1)


def header(text):
    return once(text, "const VkGpaNativeFootprint *vk_gpa_footprint_from_buffer(VkGpaNativeRange);",
        """const VkGpaNativeFootprint *vk_gpa_footprint_from_buffer(VkGpaNativeRange);
// The caller bounds the original writable range with the actual packed descriptor or shader proof.
int vk_mem_physical_shader_buffer_write(const VkMemSpan *, uint64_t bytes, VkGpaNativeRange [2], uint32_t *count);
int vk_native_physical_image_write(VkImage, VkGpaNativeRange *);
const VkGpaNativeFootprint *vk_gpa_footprint_union(const VkGpaNativeFootprint *,
    const VkGpaNativeRange *, uint32_t count);""")


def memory(text):
    start = text.index("int vk_mem_physical_buffer_write(")
    end = text.index("\n}\n", start) + 2
    return text[:end] + """

static int native_source_slice(VkGpaSourceOwner source, uint64_t offset, uint64_t bytes, VkGpaNativeRange *out) {
    if (!source.memory || offset > source.size || bytes > source.size - offset ||
        offset > UINT64_MAX - source.offset || bytes > UINT64_MAX - (source.offset + offset)) return 0;
    *out = (VkGpaNativeRange){source.memory, source.offset + offset, bytes, source.external};
    return 1;
}

int vk_mem_physical_shader_buffer_write(const VkMemSpan *span, uint64_t bytes, VkGpaNativeRange out[2], uint32_t *count) {
    if (!out || !count) return 0;
    *count = 0;
    if (vk_mem_physical_buffer_write(span, bytes, out)) {
        *count = 1;
        return 1;
    }
    if (!span || !span->buffer || !span->pool || span->alloc || !bytes || bytes > span->avail) return 0;
    plat_mutex_lock_shared(&pool_lock);
    PoolRec *pool = span->pool;
    // Shader stores to the selected mirror can also write back to the corresponding native import.
    // A shadow or missing host carrier is not an exhaustive bound for this deferred write path.
    int covered = pool->kind == POOL_IMPORT && pool->mstate == MS_ON && pool->mbuf == span->buffer &&
        pool->malloc_ && pool->buf && pool->mem && !pool->smap && !pool->salloc &&
        pool->import_hi > pool->import_lo &&
        native_source_slice(gpa_source(pool, REGULAR_STORAGE_NATIVE_MIRROR), span->offset, bytes, out) &&
        native_source_slice(gpa_source(pool, REGULAR_STORAGE_NATIVE_POOL), span->offset, bytes, out + 1);
    plat_mutex_unlock_shared(&pool_lock);
    if (covered) *count = 2;
    return covered;
}
""" + text[end:]


def image(text):
    return once(text, "int vk_native_image_hold_matches(", """int vk_native_physical_image_write(VkImage image, VkGpaNativeRange *range) {
    if (!image || !range) return 0;
    native_image_lock();
    const VkNativeImageHold *hold = *native_image_link(image);
    const VkNativePlacement *placement = hold && hold->uses && !__atomic_load_n(&hold->retired, __ATOMIC_ACQUIRE) ?
        &hold->fact.placement : NULL;
    const int known = placement && placement->memory && placement->size && placement->size <= UINT64_MAX - placement->offset;
    // The allocation envelope bounds every byte a selected optimal image view can affect.
    if (known) *range = (VkGpaNativeRange){placement->memory, placement->offset, placement->size, 0};
    plat_rmutex_unlock(&cmd_lock);
    return known;
}

int vk_native_image_hold_matches(""")


def footprint(text):
    start = text.index("    qsort(proof->ranges, capacity")
    end = text.index("    return proof;", start)
    normalize = text[start:end]
    text = text[:start] + "    gpa_footprint_normalize(proof, capacity);\n" + text[end:]
    return once(text, "static VkGpaNativeFootprint *gpa_footprint_build(", """static void gpa_footprint_normalize(VkGpaNativeFootprint *proof, uint32_t capacity) {
""" + normalize + """}

const VkGpaNativeFootprint *vk_gpa_footprint_union(const VkGpaNativeFootprint *base,
        const VkGpaNativeRange *extra, uint32_t count) {
    const uint32_t prior = base ? base->count : 0;
    if ((!prior && !count) || count > UINT32_MAX - prior || (count && !extra)) return NULL;
    for (uint32_t i = 0; i < count; ++i) {
        const VkGpaNativeRange range = extra[i];
        if (!range.memory || !range.size || range.size > UINT64_MAX - range.offset) return NULL;
    }
    VkGpaNativeFootprint *proof = footprint_allocate(prior + count, 0);
    if (!proof) return NULL;
    if (prior) memcpy(proof->ranges, base->ranges, (size_t)prior * sizeof *proof->ranges);
    if (count) memcpy(proof->ranges + prior, extra, (size_t)count * sizeof *proof->ranges);
    gpa_footprint_normalize(proof, prior + count);
    return proof;
}

static VkGpaNativeFootprint *gpa_footprint_build(""")


def mesh(text):
    before = """static void storage_images_written(VkExec *ex, int ordinary_native) {
    if (ordinary_native && (!effect_current || !effect_current->fallback)"""
    text = once(text, before, """static void finish_storage_writes(VkExec *ex, int ordinary_native, int original_graphics) {
    if (original_graphics && (!effect_current || !effect_current->fallback)""")
    boundary = text.index("\n}\n", text.index("static void finish_storage_writes(")) + 3
    text = text[:boundary] + """
static void storage_images_written(VkExec *ex, int ordinary_native) {
    finish_storage_writes(ex, ordinary_native, ordinary_native);
}
""" + text[boundary:]
    for entry in ("static void op_draw_mesh(VkExec", "static void op_draw_mesh_ind(VkExec"):
        start = text.index(entry)
        end = text.index("\n}\n", start)
        body = once(text[start:end], "    storage_images_written(ex, 0);",
                    "    finish_storage_writes(ex, 0, 1);")
        text = text[:start] + body + text[end:]
    return text


def digest(body):
    return sha256(body).hexdigest()


def main():
    parent = json.loads((PARENT / "verified-build.json").read_bytes())
    inputs = (PARENT / "input-manifest.json").read_bytes()
    archive = PARENT / "source-overlay.zip"
    assert parent["sha256"] == PARENT_SHA and digest(inputs) == parent["input_manifest_sha256"]
    assert digest(archive.read_bytes()) == parent["archive_sha256"]
    pinned = json.loads(inputs)["effective_source_inputs"]
    groups = {"writer-memory": {"vk_gpa.h": header, "vk_gpa_native_footprint.inc": footprint,
                                "vk_memory.c": memory, "vk_native_custody_memory.inc": image},
              "mesh-emission": {"vk_exec_draw.c": mesh}}
    with ZipFile(archive) as sources:
        for leaf, files in groups.items():
            hashes = {}
            output = HERE / leaf
            for name, transform in files.items():
                member = "runtime/" + name
                base = sources.read(member)
                assert digest(base) == pinned[member]
                candidate = transform(base.decode().replace("\r\n", "\n")).encode()
                path = output / member
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(candidate)
                hashes[member] = {"parent": pinned[member], "candidate": digest(candidate)}
            (output / "composition-manifest.json").write_text(json.dumps({
                "parent_exe_sha256": PARENT_SHA, "files": hashes}, indent=2) + "\n", encoding="utf-8")
            print(output)


if __name__ == "__main__":
    main()
