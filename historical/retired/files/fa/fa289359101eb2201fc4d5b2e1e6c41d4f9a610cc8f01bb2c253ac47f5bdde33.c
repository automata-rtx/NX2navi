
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
static void pool_flush(void) {
    if (pool_nw) ROUTE_CALL(ROUTE_DESC, vkUpdateDescriptorSets(vk_ctx()->device, pool_nw, pool_w, 0, NULL));
    PL.writes += pool_ni;
    pool_nw = pool_ni = 0;
    // Superseded entries remain owned while their earlier writes are still buffered in pool_w. Release only
    // after Vulkan has consumed that batch; a later recorded scene retains its separate exact-instance captures.
    uint32_t owners = PL.publication_updates;
    PL.publication_updates = 0;
    for (int i = 0; i < PL.nsets; i++) if (owners & (1u << i))
        vk_texture_publication_commit_updates(PL.publication[i]);
}
static void pool_write_to(VkDescriptorSet set, uint32_t binding, uint32_t id, VkImageView view, VkSampler samp) {
    if (pool_ni == POOL_WBATCH) pool_flush();
    if (binding < VK_POOL_KINDS) {
        // Acquire the incoming exact image before publishing its descriptor or dropping the old set hold.
        // Earlier recorded draws own independent captures even when this set changes again before submission.
        int owner = -1;
        for (int i = 0; i < PL.nsets; i++) if (PL.sets[i] == set) { owner = i; break; }
        if (owner < 0) rt_fatal("vk: descriptor write has no texture-pool owner");
        if (!PL.publication[owner])
            PL.publication[owner] = vk_texture_publication_create_indexed(VK_POOL_KINDS * VK_POOL_TEX);
        uint32_t entry = binding * VK_POOL_TEX + id;
        const VkTextureTableViewHold *held;
        if (!named_table_view(entry, &held) && pool_compatibility_views)
            held = pool_compatibility_views[entry];
        if (PL.image[entry] && !held) rt_fatal("vk: pooled image publication lost its selected owner");
        vk_texture_publication_update_table(PL.publication[owner], entry, PL.image[entry], held);
        PL.publication_updates |= 1u << owner;
        if (PL.set_rebuild[owner] == POOL_REBUILD_RETIRED)
            PL.set_repair[owner][entry / 64] &= ~(UINT64_C(1) << (entry % 64));
    }
    VkDescriptorImageInfo *image_info = &pool_ii[pool_ni++];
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
                                            .descriptorType = type, .pImageInfo = image_info};
}
static void pool_write(uint32_t binding, uint32_t id, VkImageView view, VkSampler samp) {
    if (!pool_journal_only && PL.all) {
        if ((binding == 2 || binding == 3) && !++PL.unjournaled_images)
            rt_fatal("vk: texture descriptor journal lineage exhausted");
        for (int i = 0; i < PL.nsets; i++) if (PL.sets[i]) pool_write_to(PL.sets[i], binding, id, view, samp);
        return;
    }
    if (!pool_journal_only) pool_write_to(PL.set, binding, id, view, samp);
    uint32_t e = binding * VK_POOL_TEX + id;
    if (PL.logn == UINT64_MAX) rt_fatal("vk: texture descriptor change sequence exhausted");
    PL.last[e] = PL.logn + 1;
    PL.log[PL.logn++ % POOL_LOG] = e;
}
static void pool_entry_to(VkDescriptorSet set, uint32_t e) {
    uint32_t binding = e / VK_POOL_TEX, id = e % VK_POOL_TEX;
    if (binding < VK_POOL_KINDS) {
        VkImageView v = PL.view[(size_t)binding * VK_POOL_TEX + id];
        if (v) pool_write_to(set, binding, id, v, VK_NULL_HANDLE);
    }
}
static void pool_catch_up(uint64_t from, uint64_t to) {
    VkDescriptorSet set = PL.set;
    const int rebuild = PL.set_rebuild[PL.cur];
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
    pool_flush();
    PL.set_rebuild[PL.cur] = 0;
    PL.switches++;
}
static uint32_t texture_publication_entry_at(const TextureImagePublication *publication, uint32_t index) {
    uint32_t mask = publication->entry_capacity - 1;
    uint32_t at = texture_use_hash(index, mask);
    while (texture_publication_entry_live(&publication->entries[at]) && publication->entries[at].index != index) at = (at + 1) & mask;
    return at;
}
static void texture_publication_entry_remove(TextureImagePublication *publication, uint32_t at) {
    uint32_t mask = publication->entry_capacity - 1, hole = at;
    publication->entry_count--;
    // Close the probe chain without tombstones; repeated replacement cannot force a whole-table cleanup.
    for (uint32_t next = (at + 1) & mask; texture_publication_entry_live(&publication->entries[next]); next = (next + 1) & mask) {
        uint32_t home = texture_use_hash(publication->entries[next].index, mask);
        if (((next - home) & mask) >= ((hole - home) & mask)) {
            publication->entries[hole] = publication->entries[next]; hole = next;
        }
    }
    publication->entries[hole] = (TexturePublicationEntry){0};
}
static int texture_publication_entry_retired(const TexturePublicationEntry *entry) {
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
