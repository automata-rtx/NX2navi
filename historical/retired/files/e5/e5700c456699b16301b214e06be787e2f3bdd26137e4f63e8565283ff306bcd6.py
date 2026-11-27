"""Stage selective pooled descriptor-bank repair on the exact accepted source."""
from hashlib import file_digest
import json
from pathlib import Path


OUT = Path(__file__).resolve().parents[1]
PARENT = OUT.parent / "resource-core-hybrid-player-clean-delta"
BASE = PARENT / "inputs/runtime"
LANE = OUT / "lane/runtime"
LANE.mkdir(parents=True, exist_ok=True)
receipt = json.loads((PARENT / "verified-build.json").read_bytes())
manifest = json.loads((PARENT / "input-manifest.json").read_bytes())
EXPECTED = "3ed426a666b341373cdf36f717946c5d89a7202e587b97a8c7a37d00c68c7275"


def digest(path):
    with path.open("rb") as source:
        return file_digest(source, "sha256").hexdigest()


def edit(name, replacements):
    source = BASE / name
    assert digest(source) == manifest["effective_source_inputs"]["runtime/" + name]
    original = source.read_text(encoding="utf-8")
    text = original
    for old, new in replacements:
        if text.count(old) != 1:
            raise ValueError(f"{name}: {text.count(old)} occurrences of {old!r}")
        text = text.replace(old, new)
    (LANE / name).write_text(text, encoding="utf-8")


assert digest(PARENT / "ocarina.exe") == receipt["sha256"] == EXPECTED
edit("vk_texture_lifetime.h", [
    ("int vk_texture_publication_has_retired(TextureImagePublication *publication);",
     "int vk_texture_publication_has_retired(TextureImagePublication *publication);\n"
     "// Mark invalidated descriptor entries and drop only their retired owners. The dormant set must\n"
     "// repair those entries before any later recording can use it. Existing scene captures are separate.\n"
     "uint32_t vk_texture_publication_retire_indexed(TextureImagePublication *publication, uint64_t *repair);"),
])
edit("vk_texture_uses.h", [
    ("void vk_texture_publication_release(TextureImagePublication *publication) {", """static int texture_publication_entry_retired(const TexturePublicationEntry *entry) {
    return (entry->use && entry->use->use.instance->queued) || vk_native_image_hold_retired(entry->native);
}

uint32_t vk_texture_publication_retire_indexed(TextureImagePublication *publication, uint64_t *repair) {
    if (!publication || !publication->entry_limit || !repair)
        rt_fatal("vk: invalid dormant descriptor repair");
    lock();
    if (publication->pending || publication->pending_native)
        rt_fatal("vk: retiring a descriptor publication with buffered writes");
    // Snapshot by descriptor index before removals move entries along their probe chains.
    for (uint32_t i = 0; i < publication->entry_capacity; ++i) {
        const TexturePublicationEntry *entry = &publication->entries[i];
        if (texture_publication_entry_retired(entry))
            repair[entry->index / 64] |= UINT64_C(1) << (entry->index % 64);
    }
    uint32_t removed = 0;
    for (uint32_t word = 0; word < (publication->entry_limit + 63) / 64; ++word) {
        for (uint64_t dirty = repair[word]; dirty && publication->entry_count; dirty &= dirty - 1) {
            const uint32_t index = word * 64 + (uint32_t)__builtin_ctzll(dirty);
            const uint32_t at = texture_publication_entry_at(publication, index);
            const TexturePublicationEntry old = publication->entries[at];
            if (!texture_publication_entry_live(&old) || !texture_publication_entry_retired(&old)) continue;
            texture_publication_entry_remove(publication, at);
            if (old.use && !--old.use->publication_refs) texture_publication_use_remove(publication, old.use);
            if (old.native) vk_native_image_release(old.native);
            ++removed;
        }
    }
    unlock();
    if (removed) {
        vk_texture_publication_commit_updates(publication);
        lock();
        content_collect(64);
        unlock();
    }
    return removed;
}

void vk_texture_publication_release(TextureImagePublication *publication) {"""),
])
edit("vk_exec_draw.c", [
    ("// last current; the whole set when the log has wrapped). Writes within a submission go to its own set at once, until a",
     "// last current; the per-entry last change when that segment of the log has wrapped). Writes within a submission\n"
     "// go to its own set at once, until a"),
    ("#define POOL_LOG (1u << 20)", "#define POOL_REPAIR_WORDS ((VK_POOL_KINDS * VK_POOL_TEX + 63) / 64)\n"
     "enum { POOL_REBUILD_RETIRED = 1, POOL_REBUILD_NEW = 2 };\n#define POOL_LOG (1u << 20)"),
    ("    uint8_t set_rebuild[POOL_SETS];",
     "    uint8_t set_rebuild[POOL_SETS];\n    uint64_t *set_repair[POOL_SETS];  // retired entries not yet overwritten in this dormant set"),
    ("    uint64_t *last;                    // per entry: the log position of its newest write (catch-up writes it once, there)",
     "    uint64_t *last;                    // per entry: one-based newest logical write, zero for an initial/default value"),
    ("    PL.last = calloc((size_t)VK_POOL_KINDS * VK_POOL_TEX + VK_POOL_SAMP, sizeof *PL.last);",
     "    PL.last = calloc((size_t)VK_POOL_KINDS * VK_POOL_TEX, sizeof *PL.last);"),
    ("        PL.publication[i] = NULL;\n    }\n    // The renderer is idle",
     "        PL.publication[i] = NULL;\n        free(PL.set_repair[i]);\n        PL.set_repair[i] = NULL;\n        PL.set_rebuild[i] = POOL_REBUILD_NEW;\n    }\n    // The renderer is idle"),
    ("static uint32_t pool_nw;", "static uint32_t pool_nw, pool_ni;"),
    ("    PL.writes += pool_nw;\n    pool_nw = 0;", "    PL.writes += pool_ni;\n    pool_nw = pool_ni = 0;"),
    ("    if (pool_nw == POOL_WBATCH) pool_flush();", "    if (pool_ni == POOL_WBATCH) pool_flush();"),
    ("        vk_texture_publication_update_table(PL.publication[owner], entry, PL.image[entry], held);\n"
     "        PL.publication_updates |= 1u << owner;",
     "        vk_texture_publication_update_table(PL.publication[owner], entry, PL.image[entry], held);\n"
     "        PL.publication_updates |= 1u << owner;\n"
     "        if (PL.set_rebuild[owner] == POOL_REBUILD_RETIRED)\n"
     "            PL.set_repair[owner][entry / 64] &= ~(UINT64_C(1) << (entry % 64));"),
    ("""    pool_ii[pool_nw] = (VkDescriptorImageInfo){samp, view, VK_IMAGE_LAYOUT_GENERAL};
    pool_w[pool_nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                             .dstBinding = binding, .dstArrayElement = id, .descriptorCount = 1,
                                             .descriptorType = view ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER,
                                             .pImageInfo = &pool_ii[pool_nw]};
    pool_nw++;""",
     """    VkDescriptorImageInfo *image_info = &pool_ii[pool_ni++];
    *image_info = (VkDescriptorImageInfo){samp, view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorType type = view ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
    VkWriteDescriptorSet *previous = pool_nw ? &pool_w[pool_nw - 1] : NULL;
    if (previous && previous->dstSet == set && previous->dstBinding == binding &&
        previous->descriptorType == type && previous->dstArrayElement + previous->descriptorCount == id) {
        // Images in one adjacent run already occupy consecutive image-info records.
        previous->descriptorCount++;
        return;
    }
    pool_w[pool_nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                            .dstBinding = binding, .dstArrayElement = id, .descriptorCount = 1,
                                            .descriptorType = type, .pImageInfo = image_info};"""),
    ("    PL.last[e] = PL.logn;\n    PL.log[PL.logn++ % POOL_LOG] = e;",
     "    if (PL.logn == UINT64_MAX) rt_fatal(\"vk: texture descriptor change sequence exhausted\");\n"
     "    PL.last[e] = PL.logn + 1;\n    PL.log[PL.logn++ % POOL_LOG] = e;"),
    ("""    if (PL.set_rebuild[PL.cur] || to - from > POOL_LOG) {   // the log has wrapped since: every entry
        PL.rewrites++;
        for (uint32_t e = 0; e < VK_POOL_KINDS * VK_POOL_TEX; e++) pool_entry_to(set, e);
    } else {
        // each entry once, at its newest write: an entry written again later (also by this submission's own sync,
        // which wrote it into this set already) is skipped at the older positions
        PL.catchup += to - from;
        for (uint64_t q = from; q < to; q++) {
            uint32_t e = PL.log[q % POOL_LOG];
            if (PL.last[e] == q) pool_entry_to(set, e), PL.written++;
        }
    }
    pool_flush();""",
     """    const int rebuild = PL.set_rebuild[PL.cur];
    if (rebuild == POOL_REBUILD_NEW) {
        // A newly allocated bank has no previous physical descriptor contents.
        PL.rewrites++;
        for (uint32_t e = 0; e < VK_POOL_KINDS * VK_POOL_TEX; e++) pool_entry_to(set, e);
    } else {
        PL.catchup += to - from;
        if (to - from > POOL_LOG) {
            // Lost journal history changes how we enumerate, not the validity of unchanged descriptors.
            // A newer stamp past 'to' was written directly into our current bank by this refresh.
            for (uint32_t e = 0; e < VK_POOL_KINDS * VK_POOL_TEX; ++e) {
                const uint64_t last = PL.last[e];
                if (last > from && last <= to) pool_entry_to(set, e), PL.written++;
            }
        } else {
            for (uint64_t q = from; q < to; q++) {
                const uint32_t e = PL.log[q % POOL_LOG];
                if (PL.last[e] == q + 1) pool_entry_to(set, e), PL.written++;
            }
        }
        if (rebuild == POOL_REBUILD_RETIRED) {
            uint64_t *repair = PL.set_repair[PL.cur];
            for (uint32_t word = 0; word < POOL_REPAIR_WORDS; ++word) {
                while (repair[word]) {
                    const uint32_t e = word * 64 + (uint32_t)__builtin_ctzll(repair[word]);
                    if (!PL.view[e]) rt_fatal("vk: retired descriptor has no reconciled view");
                    pool_entry_to(set, e);
                }
            }
        }
    }
    pool_flush();"""),
    ("    int changed = pool_compatibility_drop(0);",
     "    if (pool_nw || PL.publication_updates) pool_flush();\n    int changed = pool_compatibility_drop(0);"),
    ("""        named_marks_harvest(i);
        TextureImagePublication *old = PL.publication[i];
        PL.publication[i] = NULL;
        PL.set_rebuild[i] = 1;
        changed = 1; pool_reclaim_sets++;
        vk_texture_publication_release(old);""",
     """        named_marks_harvest(i);
        if (!PL.set_repair[i]) {
            PL.set_repair[i] = calloc(POOL_REPAIR_WORDS, sizeof *PL.set_repair[i]);
            if (!PL.set_repair[i]) rt_fatal("vk: retaining dormant descriptor repair bits");
        }
        if (vk_texture_publication_retire_indexed(PL.publication[i], PL.set_repair[i])) {
            // The retired slots will be repaired on ordinary, lease-safe bank activation.
            // Keep unrelated descriptor custody live and leave the dormant Vulkan set untouched here.
            PL.set_rebuild[i] = POOL_REBUILD_RETIRED;
            changed = 1;
            pool_reclaim_sets++;
        }"""),
    ("    PL.set_rebuild[index] = 1;", "    PL.set_rebuild[index] = POOL_REBUILD_NEW;"),
    ("        PL.set_fence[i] = PL.set_synced[i] = 0;\n        sampler_publication_reset(i);",
     "        PL.set_fence[i] = PL.set_synced[i] = 0;\n"
     "        free(PL.set_repair[i]);\n        PL.set_repair[i] = NULL;\n        sampler_publication_reset(i);"),
])
verification = dict(parent=EXPECTED, source={p.name:digest(p) for p in sorted(LANE.iterdir())})
(OUT/"offline/source-closure.json").write_text(json.dumps(verification,indent=2)+"\n",encoding="utf-8")
