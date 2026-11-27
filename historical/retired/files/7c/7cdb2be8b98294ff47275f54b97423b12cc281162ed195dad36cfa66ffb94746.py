"""Run the production view holder, material lifetime and publication node code at stock-scale cardinality."""

from pathlib import Path
import subprocess


HERE = Path(__file__).resolve().parent
SOURCE = HERE / "table-source/runtime"
PARENT = HERE.parent / "resource-core-hybrid-12d"
BASE = PARENT / "baseline-60e58dbb/runtime"
CLANG = Path("C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe")


def between(source, begin, end):
    a = source.index(begin)
    return source[a:source.index(end, a)]


def main():
    uses = (PARENT / "inputs/runtime/vk_texture_uses.h").read_text(encoding="utf-8")
    assert "content_use(entry)" not in (SOURCE / "texture_table_sample.inc").read_text()
    assert "if (!named_table_preparing) content_use(e)" in (SOURCE / "vk_texture.c").read_text()
    prelude = """#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint64_t VkImage;
typedef void *VmaAllocation;
typedef struct { uint32_t value; } ImgKey;
#include "vk_texture_material.h"
#include "nvn_hmap.h"
enum { DISTINCT = 5500, PREFIXES = 120, BANKS = 4, DIRECT = 36 };
typedef struct { uint64_t generation; } VkNativeImageFact;
typedef struct VkNativeImageHold { VkNativeImageFact fact; uint32_t refs; } VkNativeImageHold;
typedef struct VkTextureTableViewHold VkTextureTableViewHold;
void vk_texture_table_view_hold_retain(VkTextureTableViewHold *held);
static VkNativeImageHold natives[DISTINCT + 1];
static VkNativeImageHold *vk_native_image_hold_selected(VkImage image) {
    if (!image || image > DISTINCT) return NULL;
    VkNativeImageHold *hold = &natives[image];
    assert(hold->fact.generation);
    hold->refs++;
    return hold;
}
static int vk_native_image_fact(VkNativeImageHold *hold, VkNativeImageFact *out, void *writer) {
    (void)writer;
    if (!hold || !hold->refs) return 0;
    *out = hold->fact;
    return 1;
}
static void vk_native_image_retain(VkNativeImageHold *hold) { if (hold) { assert(hold->refs); hold->refs++; } }
static void vk_native_image_release(VkNativeImageHold *hold) { if (hold) { assert(hold->refs); hold->refs--; } }
static int vk_native_image_hold_retired(VkNativeImageHold *hold) { (void)hold; return 0; }
static unsigned lock_depth;
static void lock(void) { lock_depth++; }
static void unlock(void) { assert(lock_depth); lock_depth--; }
static void rt_fatal(const char *fmt, ...) { fputs(fmt, stderr); abort(); }
"""
    definitions = (
        between(uses, "enum { TEXTURE_USE_BUCKETS", "typedef struct TextureNativeUse")
        + between(uses, "typedef struct TexturePublicationNative", "static int texture_publication_entry_live")
        + "static struct { TextureMaterialInstance *images[TEXTURE_IMAGE_BUCKETS]; uint32_t nodes; } texture_uses;\n"
        + between(uses, "static unsigned texture_use_hash", "static TextureUseBatch *texture_use_active")
        + between(uses, "static void texture_publication_use_remove", "static void texture_publication_native_updates")
        + (SOURCE / "texture_table_view_hold.inc").read_text(encoding="utf-8").replace('#include "vk_texture_table.h"', '')
    )
    cases = """
static TextureMaterialLedger ledger;
static TextureMaterial materials[DISTINCT];
static VkTextureTableViewHold *desired[DISTINCT];
static TextureImagePublication banks[BANKS];

int main(void) {
    for (unsigned i = 0; i < DISTINCT; ++i) {
        VkImage image = i + 1;
        natives[image].fact.generation = image;
        assert(texture_material_init(&materials[i], &ledger, image, (void *)(uintptr_t)image,
                                      &(ImgKey){i}, 4096, 1));
        materials[i].ready = 1;
        content_use_image_add(materials[i].resident.instance);
        desired[i] = vk_texture_table_view_hold_locked(image);
        assert(desired[i] && texture_uses.nodes == i + 1);
    }
    assert(!vk_texture_table_view_hold_locked(0));
    for (unsigned bank = 0; bank < BANKS; ++bank)
        for (unsigned i = 0; i < DISTINCT; ++i)
            texture_use_insert(&banks[bank].head, banks[bank].buckets, materials[i].resident.instance, NULL);

    // Retain an already selected physical version across affinity change and material eviction. An
    // admitted future publication must fork the detached instance, even after the old bank settles.
    TextureMaterialResidency old = texture_material_take_residency(&materials[0]);
    assert(old.image == 1 && old.instance->queued && vk_texture_table_view_retired_locked(desired[0]));
    unsigned high = texture_uses.nodes;
    for (unsigned prefix = 0; prefix < PREFIXES; ++prefix) {
        for (unsigned i = 0; i < DISTINCT; ++i) {
            VkTextureTableViewHold *another_kind = vk_texture_table_view_hold_locked(i + 1);
            assert(another_kind == desired[i]);
            vk_texture_table_view_hold_release(another_kind);
        }
        TextureImagePublication direct = {0};
        for (unsigned i = 0; i < DIRECT; ++i) {
            TextureMaterialInstance *instance = i ? materials[i].resident.instance : old.instance;
            assert(texture_use_insert(&direct.head, direct.buckets, instance, NULL)->use.instance == instance);
        }
        if (high < texture_uses.nodes) high = texture_uses.nodes;
        while (direct.head) texture_publication_use_remove(&direct, direct.head);
        assert(texture_uses.nodes == (BANKS + 1) * DISTINCT);
    }
    assert((uint64_t)DISTINCT * PREFIXES > TEXTURE_USE_LIMIT);
    assert(high == (BANKS + 1) * DISTINCT + DIRECT);
    for (unsigned bank = 0; bank < BANKS; ++bank)
        while (banks[bank].head) texture_publication_use_remove(&banks[bank], banks[bank].head);
    assert(!texture_material_instance_defer_ready(old.instance));
    for (unsigned i = 0; i < DISTINCT; ++i) {
        vk_texture_table_view_hold_release(desired[i]);
        assert(!natives[i + 1].refs);
    }
    assert(texture_material_instance_defer_ready(old.instance));
    assert(!texture_uses.nodes && !texture_table_view_holds.n && !lock_depth);
    printf("real table holders: %u distinct, %u exact prefixes, high %u material nodes, old duplicate count %llu\\n",
           DISTINCT, PREFIXES, high, (unsigned long long)DISTINCT * PREFIXES);
}
"""
    out = HERE / "host-check"
    out.mkdir(exist_ok=True)
    unit = out / "table_materials.c"
    binary = out / "table_materials.exe"
    unit.write_text(prelude + definitions + cases, encoding="utf-8")
    subprocess.run([CLANG, "-O2", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-I", BASE,
                    unit, "-o", binary], check=True)
    subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
