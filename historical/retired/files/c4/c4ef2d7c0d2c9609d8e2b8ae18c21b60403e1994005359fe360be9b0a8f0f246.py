"""Exercise the actual descriptor-bank functions against an independent CPU descriptor model."""
import argparse
from pathlib import Path
import re
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
PARSER = argparse.ArgumentParser(description=__doc__)
PARSER.add_argument("--runtime", type=Path, default=ROOT/"lane/runtime")
PARSER.add_argument("--clang", type=Path, default=Path.home()/
    "AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe")
ARGS = PARSER.parse_args()
RUNTIME = ARGS.runtime
DRAW = (RUNTIME / "vk_exec_draw.c").read_text(encoding="utf-8")
USES = (RUNTIME / "vk_texture_uses.h").read_text(encoding="utf-8")



def extract(text, name):
    starts = re.findall(r"(?m)^(?:static )?[^;{}\n]+\b" + name + r"\([^;{}]*?\) \{", text)
    assert len(starts) == 1, (name, len(starts))
    start = text.index(starts[0])
    end = text.index("\n}\n", start) + len("\n}")
    return text[start:end]


SHIM = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned VkDescriptorSet, VkImageView, VkSampler, VkImage, VkDescriptorType;
enum { VK_POOL_KINDS = 2, VK_POOL_TEX = 8, POOL_WBATCH = 8, POOL_LOG = 8 };
enum { POOL_REBUILD_RETIRED = 1, POOL_REBUILD_NEW = 2, POOL_REPAIR_WORDS = 1 };
enum { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, VK_DESCRIPTOR_TYPE_SAMPLER,
       VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_IMAGE_LAYOUT_GENERAL };
#define VK_NULL_HANDLE 0
#define CELLS (VK_POOL_KINDS * VK_POOL_TEX)
typedef struct {VkSampler sampler; VkImageView view; int layout;} VkDescriptorImageInfo;
typedef struct {
    int sType;
    VkDescriptorSet dstSet;
    uint32_t dstBinding, dstArrayElement, descriptorCount;
    VkDescriptorType descriptorType;
    VkDescriptorImageInfo *pImageInfo;
} VkWriteDescriptorSet;
typedef struct {uint32_t retired, refs;} VkNativeImageHold;
typedef struct {int queued, required;} Material;
typedef struct TextureUseNode {
    struct {Material *instance;} use;
    uint32_t publication_refs;
} TextureUseNode;
typedef struct VkTextureTableViewHold { unsigned owner; } VkTextureTableViewHold;
typedef struct {
    uint32_t index;
    TextureUseNode *use;
    VkImage image;
    VkNativeImageHold *native;
} TexturePublicationEntry;
typedef struct TextureImagePublication {
    uint32_t entry_limit, entry_capacity, entry_count;
    TexturePublicationEntry *entries;
    void *pending, *pending_native;
    unsigned fake_index;
} TextureImagePublication;
static struct {unsigned device;} ctx;
static unsigned driver[3][3][VK_POOL_TEX], driver_calls, driver_runs, driver_items;
static unsigned committed[3], ownership[3][CELLS], collected, depth;
#define ROUTE_CALL(kind, call) (call)
#define rt_fatal(...) abort()
#define vk_ctx() (&ctx)
static struct {
    VkDescriptorSet set, sets[3];
    uint32_t nsets, cur, all;
    TextureImagePublication *publication[3];
    uint64_t *set_repair[3];
    unsigned char set_rebuild[3];
    uint32_t publication_updates;
    VkImage image[CELLS];
    VkImageView view[CELLS];
    uint64_t last[CELLS], logn, unjournaled_images;
    uint32_t log[POOL_LOG];
    uint64_t writes, rewrites, catchup, written, switches;
} PL;
static VkWriteDescriptorSet pool_w[POOL_WBATCH];
static VkDescriptorImageInfo pool_ii[POOL_WBATCH];
static uint32_t pool_nw, pool_ni;
static int pool_journal_only;
static VkTextureTableViewHold holds[CELLS], **pool_compatibility_views;
static TextureImagePublication pubs[3];
static int named_table_view(uint32_t entry, const VkTextureTableViewHold **held) {
    *held = PL.image[entry] ? &holds[entry] : NULL;
    return 1;
}
static TextureImagePublication *vk_texture_publication_create_indexed(uint32_t entries) {
    assert(entries == CELLS);
    return &pubs[PL.cur];
}
static void vk_texture_publication_update_table(TextureImagePublication *p, uint32_t e, VkImage image,
                                               const VkTextureTableViewHold *held) {
    assert(!!image == !!held);
    ownership[p->fake_index][e] = held ? held->owner : 0;
}
static void vk_texture_publication_commit_updates(TextureImagePublication *p) {
    assert(!depth);
    ++committed[p->fake_index];
}
static void vkUpdateDescriptorSets(unsigned dev, unsigned count, VkWriteDescriptorSet *wr, unsigned z, void *none) {
    (void)dev; (void)z; (void)none;
    driver_calls++;
    driver_runs += count;
    for (unsigned i = 0; i < count; ++i) {
        const VkWriteDescriptorSet *w = &wr[i];
        assert(w->dstArrayElement + w->descriptorCount <= VK_POOL_TEX);
        assert(w->descriptorCount > 0);
        for (unsigned j = 0; j < w->descriptorCount; ++j) {
            assert(w->pImageInfo[j].layout == VK_IMAGE_LAYOUT_GENERAL);
            const unsigned binding = w->dstBinding, element = w->dstArrayElement + j;
            unsigned value = binding < VK_POOL_KINDS ? w->pImageInfo[j].view : w->pImageInfo[j].sampler;
            driver[w->dstSet - 1][binding][element] = value;
            driver_items++;
        }
    }
}
static void lock(void) { assert(!depth); ++depth; }
static void unlock(void) { assert(depth == 1); --depth; }
static int vk_native_image_hold_retired(VkNativeImageHold *native) { return native && native->retired; }
static void vk_native_image_release(VkNativeImageHold *native) { if (!native || !native->refs) exit(42); --native->refs; }
static void texture_publication_use_remove(TextureImagePublication *p, TextureUseNode *node) {
    (void)p;
    assert(depth && !node->publication_refs);
    node->use.instance->required = 0;
}
static void content_collect(unsigned n) { assert(depth && n == 64); ++collected; }
static int texture_publication_entry_live(const TexturePublicationEntry *e) { return e->native || e->use; }
static uint32_t texture_use_hash(uint32_t x, uint32_t mask) { return (x * 3) & mask; }
static void named_marks_check(unsigned idx) { (void)idx; }
static void rt_log(const char *fmt, ...) { (void)fmt; }
static void vk_texture_bucket_stats(char *out, size_t n) { memset(out, 0, n); }
"""

# Extract the implementation before the rate-limited debug dump. The same scope returns to the caller.
catch_up = DRAW[DRAW.index("static void pool_catch_up("):DRAW.index('    if (PL.switches % 3600 == 0) {   // diagnosis:')]
FUNCS = "\n".join(extract(DRAW,n) for n in ("pool_flush","pool_write_to","pool_write","pool_entry_to")) + "\n" + catch_up + "}\n"
FUNCS += "\n".join(extract(USES,n) for n in ("texture_publication_entry_at","texture_publication_entry_remove",
                                              "texture_publication_entry_retired","vk_texture_publication_retire_indexed"))
CHECK = r"""
static void select_set(unsigned index) { PL.cur = index; PL.set = PL.sets[index]; }

static void update(unsigned entry, unsigned value, unsigned owner) {
    PL.image[entry] = value;
    PL.view[entry] = value + 1000;
    holds[entry].owner = owner;
    pool_write(entry / VK_POOL_TEX, entry % VK_POOL_TEX, PL.view[entry], 0);
}

static void check_bank(unsigned index) {
    for (unsigned e = 0; e < CELLS; ++e) {
        assert(driver[index][e / VK_POOL_TEX][e % VK_POOL_TEX] == PL.view[e]);
        assert(ownership[index][e] == (PL.image[e] ? holds[e].owner : 0));
    }
}

static void check_retirement(void) {
    TexturePublicationEntry entries[16] = {0};
    TextureImagePublication p = {.entry_limit=CELLS,.entry_capacity=16,.entries=entries};
    Material old = {.queued=1,.required=1}, live = {.queued=0,.required=1};
    TextureUseNode retire_alias = {{&old},2}, keep = {{&live},1};
    VkNativeImageHold native = {.retired=1,.refs=1};
    entries[texture_publication_entry_at(&p,2)] = (TexturePublicationEntry){2,&retire_alias,11,NULL};
    entries[texture_publication_entry_at(&p,3)] = (TexturePublicationEntry){3,&retire_alias,11,NULL};
    entries[texture_publication_entry_at(&p,7)] = (TexturePublicationEntry){7,&keep,8,NULL};
    entries[texture_publication_entry_at(&p,9)] = (TexturePublicationEntry){9,NULL,16,&native};
    p.entry_count = 4;
    uint64_t repair = 1u << 5;
    assert(vk_texture_publication_retire_indexed(&p,&repair) == 3);
    assert(p.entry_count == 1 && !old.required && live.required && !native.refs && collected == 1);
    assert(repair == ((1u<<2)|(1u<<3)|(1u<<5)|(1u<<9)));
    assert(vk_texture_publication_retire_indexed(&p,&repair) == 0);
    assert(entries[texture_publication_entry_at(&p,7)].use == &keep);
}

int main(void) {
    PL.nsets = 3;
    for (unsigned index = 0; index < 3; ++index) {
        PL.sets[index] = index+1;
        PL.publication[index] = &pubs[index];
        pubs[index].fake_index = index;
    }
    select_set(0);
    PL.all = 1;
    for (unsigned e = 0; e < CELLS; ++e) update(e,e+1,e+200);
    pool_flush();
    PL.all = 0;
    check_bank(0); check_bank(1); check_bank(2);
    assert(!PL.logn && PL.writes == 3*CELLS);

    // Keep order across a repeated write and then let journal catch-up select only its latest value.
    update(0,14,31); update(0,15,30); update(3,19,39); pool_flush();
    select_set(1);
    uint64_t before = PL.writes;
    pool_catch_up(0,PL.logn);
    assert(PL.writes - before == 2);
    check_bank(1);

    // The sealed bank was dormant through a wrapped journal. Most cells did not change.
    select_set(0);
    for (unsigned i = 0; i < 24; ++i) {
        update(0,20+i,32); update(3,40+i,65); update(10,60+i,112);
    }
    pool_flush();
    select_set(2);
    uint64_t to = PL.logn;
    update(10,111,123);   // current bank already got the newest value
    pool_flush();
    before = PL.writes;
    pool_catch_up(0,to);
    assert(PL.writes-before == 2);
    assert(!PL.rewrites);
    check_bank(2);

    // A retired cell's selected ownership must be restored even when the journal did not record anything.
    uint64_t repair = (1u<<1)|(1u<<4)|(1u<<9);
    PL.set_repair[2] = &repair;
    PL.set_rebuild[2] = POOL_REBUILD_RETIRED;
    ownership[2][1] = ownership[2][4] = ownership[2][9] = 0;
    uint64_t synced = PL.logn;
    update(9,201,220);   // this operation repairs one invalid cell directly
    assert(repair == ((1u<<1)|(1u<<4)));
    pool_flush();
    before = PL.writes;
    pool_catch_up(synced,synced);
    assert(!repair && !PL.set_rebuild[2] && PL.writes-before == 2);
    check_bank(2);

    // A newly allocated set writes everything, but contiguous image infos need only two Vulkan write structs.
    select_set(1);
    memset(driver[1],0,sizeof driver[1]);
    PL.set_rebuild[1] = POOL_REBUILD_NEW;
    unsigned runs = driver_runs, calls = driver_calls;
    before = PL.writes;
    pool_catch_up(PL.logn,PL.logn);
    assert(PL.writes-before == CELLS && PL.rewrites == 1);
    assert(driver_runs-runs == 2 && driver_calls-calls == 2);
    check_bank(1);

    // Samplers and different array bindings can never merge across Vulkan binding boundaries.
    pool_write_to(2,VK_POOL_KINDS,0,0,71);
    pool_write_to(2,VK_POOL_KINDS,1,0,72);
    pool_write_to(2,1,1,PL.view[9],0);
    assert(pool_nw == 2 && pool_ni == 3);
    pool_flush();
    assert(driver[1][2][0]==71 && driver[1][2][1]==72);
    assert(driver_items == PL.writes);
#ifdef BANK_INDIRECT_CHAIN
    // Indirect publication advances only the desired state and history. Lazy direct fallback
    // must then repair its original physical bank from that history before binding.
    const uint64_t held_seq = PL.logn;
    select_set(1);
    before = PL.writes;
    unsigned held_view = driver[1][0][2];
    pool_journal_only = 1;
    update(2,205,615);
    pool_journal_only = 0;
    assert(driver[1][0][2] == held_view && PL.logn == held_seq+1 && PL.writes == before);
    pool_catch_up(held_seq,PL.logn);
    assert(PL.writes == before+1 && driver[1][0][2] == PL.view[2] && ownership[1][2] == 615);
#endif
    check_retirement();
    puts("Descriptor bank checks passed: sparse repairs, wrapped history, new bank, custody and Vulkan batching.");
    return 0;
}
"""

integrated = "static int pool_journal_only;" in DRAW
fixture = ROOT / ("offline/check_bank_integrated.c" if integrated else "offline/check_bank.c")
fixture.write_text(SHIM + FUNCS + CHECK,encoding="utf-8")
exe = fixture.with_suffix(".exe")
subprocess.run([str(ARGS.clang),"-std=gnu17","-O2",*(["-DBANK_INDIRECT_CHAIN"] if integrated else []),
                str(fixture),"-o",str(exe)],check=True)
subprocess.run([str(exe)],check=True)
