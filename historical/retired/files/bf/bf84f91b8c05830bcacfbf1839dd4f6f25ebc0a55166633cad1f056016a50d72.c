// The device address table: GPU address pages to Vulkan buffer device addresses, for the global memory accesses the
// translator finds no storage buffer for (translator patch 0030: GlobalToStorage TryKeepDeviceAddressAccess, and the
// SPIR-V back end's GetDeviceAddressPointer, which reads this layout). Ocarina's foliage, instance and light data reach
// their buffers through pointers the shaders read from other buffers at an index (a phi of constant-buffer pointers and
// loaded ones, a pointer spilled to local memory and loaded again); those accesses read 0 before, which drew interiors
// and shadowed areas black and dropped instanced foliage.
//
// One storage buffer of 32-bit words, bound whole to every shader that declares it (res.json "table", cb_slot 0x40):
//   words 0-1    the device address of a zeroed 4 KiB buffer, which an address no page maps reads and writes instead
//   word 2       the word index of the records (REC_WORD)
//   words 3-4    the device address of a 4 KiB scratch buffer, where a twin write goes when its page has no twin
//   words 16..   L1: 65536 entries, one per 16 MiB of the 40-bit GPU address space, the index of its L2 block (0: none)
//   word 65552   L2 blocks of 4096 entries, one per 4 KiB page: the record of the buffer that holds the page (0: none)
//   REC_WORD     records of four words: the buffer's device address minus the GPU address of its byte 0, then the same
//                for the page's twin (low words first)
// The twin: a pool with a VRAM mirror (vk_memory.c mirror_create) has the mirror in its record's first address and its
// imported buffer, guest memory, in the second; any other record has the same buffer in both. Shaders read through the
// first and write through both (translator patch 0034): the GPU's writes through the table are not recorded as GPU
// writes (vk_exec_draw.c ssbo_info), so with the mirror alone the CPU never saw them, and a sync of a page the CPU wrote
// copied the stale guest page over them. The game's compute passes write tree and foliage records this way, and a
// record overwritten so drew a tree stretched into a column reaching the sky (Hyrule Field, Kakariko, Death Mountain).
// A record a page entry names is never written: a new mapping takes a new record, and a record goes back to the free
// list only once the GPU finished every submission issued while a page could still name it (vk_completion_add). Page
// and L1 entries are single 32-bit stores, so a shader that reads the table while it changes sees the old mapping or
// the new one, never half of each. The CPU keeps a copy (shadow) for its reads: the GPU copy is often device memory
// behind the PCIe BAR, slow to read back.
//
// An L2 block whose last page is unmapped leaves its L1 entry at once (blocks_release) and serves another 16 MiB range
// once the GPU finished every submission issued while a shader could still have read the old L1 entry: until then it
// holds only zeros, which read as unmapped. The game's allocator hands out pool addresses that climb through the 64 GiB
// alias region, so blocks kept for good ran out after 16 GiB of ranges ever mapped (39 minutes of play, six areas), and
// every pool created after that stayed out of the table: its pointers read zeros, as before the table existed. A range
// mapped again while its block still waits takes that block back (block_take), so a pool freed and made again at its
// address within a frame holds no second block.
//
// NX2NAVI_GPA=0 turns the table off: the translator is told the host has no device addresses (those accesses read 0).
// NX2NAVI_GPA_EMPTY=1 keeps it empty, so every access through it reads the zero buffer (diagnosis).
// Mirrored pools are not synced for the table's readers (vk_exec_draw.c ssbo_info says why). With shadow storage the
// pools are copies of guest memory, which a guest submission that binds the table (vk_exec_draw.c ssbo_info) brings up
// to date with the pages the CPU wrote, once, before the part is submitted (vk_memory.c vk_mem_shadow_sync). There
// the twin of a mirrored pool is its shadow copy, not guest memory, and what a shader stores through the table is not
// noted as a GPU write: it does not come back to guest memory, and the next whole copy-in of its page overwrites it.
// vk_memory.c "Pages a shader stores into through the device address table" has the sequence, what was measured, and
// the switch that keeps the stores (NX2NAVI_SHADOW_TABLE_STORES).
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "vk.h"
#include "resource_core_vma.h"
#include "vk_concrete_budget.h"
#include "vk_gpa.h"
#include "vk_regular_device_buffer.h"
#include "platform/platform.h"
#include "resource_core_registry.h"

#define L1_WORD 16u
#define L1_N 65536u
#define L2_WORD (L1_WORD + L1_N)
#define L2_N 4096u                     // pages per block: 16 MiB
#define BLOCKS 1024u                   // L2 blocks: 16 GiB of mapped GPU address space; block 0 stays zero
#define REC_WORD (L2_WORD + BLOCKS * L2_N)
#define RECS 65536u                    // record 0 means none
#define REC_WORDS 4u                   // words per record
#define WORDS (REC_WORD + RECS * REC_WORDS)
#define PAGE_SHIFT 12
#define GPA_TABLE_PAGE_WORDS 1024u
#define GPA_TABLE_PAGES ((WORDS + GPA_TABLE_PAGE_WORDS - 1) / GPA_TABLE_PAGE_WORDS)

static struct {
    int state;                         // 0 untried, 1 on, -1 off
    VkBuffer buf, dummy, scratch;
    VmaAllocation alloc, dummy_alloc, scratch_alloc;
    RcBudgetTicket host_storage;
    volatile uint32_t *gpu;            // the mapped table
    uint32_t *cpu;                     // its shadow
    uint32_t nblocks;                  // L2 blocks ever handed out (block 0 is the zero block)
    uint16_t blk_pages[BLOCKS];        // pages each block maps
    uint16_t blk_l1[BLOCKS];           // the L1 entry that names it, or named it while it waits
    uint8_t blk_wait[BLOCKS];          // off L1, waiting for the GPU (blocks_release)
    uint32_t blk_gen[BLOCKS];          // releases so far: a block taken back and released again has two callbacks
    uint16_t free_blks[BLOCKS];        // empty blocks whose fence completed
    uint32_t nfree_blk, blk_waiting;
    uint64_t blk_returned;             // blocks taken off L1 so far
    uint32_t nrec;                     // records handed out, free ones aside
    uint32_t *free_recs, nfree;        // records whose fence completed
    uint64_t mapped_pages, maps, unmaps, refused;
    struct {
        uint64_t lo, hi, canonical_lo, canonical_hi;
        uint32_t next, prev;
        int cpu_visible;
        VkGpaSourceOwner source, twin;
        uint64_t buffer_base, twin_base;
    } authority[RECS];
    uint32_t authority_head;
    uint32_t pages_by_record[RECS];
    uint64_t topology, page_changed[GPA_TABLE_PAGES];
} G;
static PlatMutex gpa_lock = PLAT_MUTEX_INIT;

typedef struct {
    uint64_t lo, hi;
    RcRegistryWrite ticket;
    RcSourceRange *uncertain;
    uint32_t count, capacity;
} GpaWriteRange;
typedef struct GpaSceneManifest {
    struct GpaSceneManifest *next;
    uint64_t scene;
    uint32_t refs;
    GpaWriteRange uncertainty;
} GpaSceneManifest;
static GpaSceneManifest *scene_manifests;
struct VkGpaWriteScope {
    struct VkGpaWriteScope *next;
    GpaWriteRange *ranges;
    uint32_t count;
    VkGpaEffectRange *effects;
    uint32_t effect_count;
    int whole_domain;
    RcRegistryPosition position;
    uint64_t immutable_topology, staged_topology;
    VkGpaNativeFootprint *footprint;
    GpaSceneManifest *manifest;
};
static VkGpaWriteScope *write_scopes;
static struct {uint64_t scopes,mappings,uncertainty,begin_ns,end_ns,map_joins,manifests,manifest_reuses;uint32_t live,peak;} writer_cost;

// The pending reservation is symbolic: an unknown shader needs one domain ticket, not one ticket per mapped pool.
// Only uncertain visibility intervals are materialized, and only at real completion do they replace the reservation.
static void write_range_uncertain(GpaWriteRange *r, uint64_t lo, uint64_t hi) {
    if (hi <= lo) return;
    for (uint32_t i=0; i<r->count;) {
        RcSourceRange old=r->uncertain[i]; uint64_t end=old.offset+old.size;
        if (end < lo || old.offset > hi) { i++; continue; }
        if (old.offset < lo) lo=old.offset;
        if (end > hi) hi=end;
        r->uncertain[i]=r->uncertain[--r->count];
        i=0;
    }
    if (r->count==r->capacity) {
        uint32_t n=r->capacity?r->capacity*2:8;
        void *p=realloc(r->uncertain,(size_t)n*sizeof *r->uncertain);
        if (!p) rt_fatal("vk_gpa: uncertainty allocation failed");
        r->uncertain=p; r->capacity=n;
    }
    r->uncertain[r->count++]=(RcSourceRange){1,lo,hi-lo};writer_cost.uncertainty++;
}

// gpa_lock held. Direct mappings have guest identity. Canonical aliases are already excluded from ordinary source
// eligibility by the physical pool's lifetime hold; expanding this same producer retains them across remapping.
static void write_scope_mapping(VkGpaWriteScope *scope, uint64_t lo, uint64_t hi, int cpu_visible,
                                uint64_t canonical_lo, uint64_t canonical_hi) {
    if (scope->immutable_topology) return;
    if(scope->manifest) {
        if(!cpu_visible)write_range_uncertain(&scope->manifest->uncertainty,lo,hi);
        return;
    }
    for (uint32_t i=0; i<scope->count; i++) {
        GpaWriteRange *r=&scope->ranges[i];
        uint64_t begin=scope->whole_domain?lo:scope->effects[i].addr;
        uint64_t end=scope->whole_domain?hi:begin+scope->effects[i].size;
        if (begin<lo) begin=lo;
        if (end>hi) end=hi;
        if (end<=begin) continue;
        if (!cpu_visible) write_range_uncertain(r,begin,end);
        // Canonical CPU storage belongs to a PHYSICAL PoolRec whose UNKNOWN lifetime hold is published before
        // this mapping, survives every in-flight command, and becomes foreign on actual pool destruction. Repeating
        // it as a bounding interval between unrelated virtual/CPU addresses would exclude unrelated ordinary data.
        // That explicit hold owns canonical uncertainty; this producer owns only its raw guest-address effects.
        (void)canonical_lo;(void)canonical_hi;
    }
}

static void authority_map_alias(uint32_t rec, uint64_t lo, uint64_t hi, int cpu_visible,
                                uint64_t canonical_lo, uint64_t canonical_hi, VkGpaSourceOwner source) {
    G.authority[rec]=(typeof(G.authority[rec])){.lo=lo,.hi=hi,.canonical_lo=canonical_lo,
        .canonical_hi=canonical_hi,.next=G.authority_head,.cpu_visible=cpu_visible,.source=source};
    if (G.authority_head) G.authority[G.authority_head].prev=rec;
    G.authority_head=rec;
    // An unknown effect's visibility uncertainty is shared by its scene, but its producer order and ticket are not.
    // Publish each new mapping once per scene before GPU page-table publication, including after an unmap/remap.
    for(GpaSceneManifest *m=scene_manifests;m;m=m->next) {
        writer_cost.map_joins++;
        if(!cpu_visible)write_range_uncertain(&m->uncertainty,lo,hi);
    }
    for (VkGpaWriteScope *s=write_scopes;s;s=s->next) if(!s->manifest && s->count) {
        writer_cost.map_joins++;write_scope_mapping(s,lo,hi,cpu_visible,canonical_lo,canonical_hi);
    }
}
static void authority_map(uint32_t rec, uint64_t lo, uint64_t hi, int cpu_visible, VkGpaSourceOwner source) {
    authority_map_alias(rec,lo,hi,cpu_visible,0,0,source);
}

static VkGpaWriteScope *write_scope_begin(const VkGpaEffectRange *effects,uint32_t count,int whole_domain,
                                         RcRegistryPosition position) {
    uint64_t start=plat_now_ns();
    VkGpaWriteScope *scope=calloc(1,sizeof *scope);
    if (!scope) rt_fatal("vk_gpa: write scope allocation failed");
    scope->whole_domain=whole_domain;
    scope->position=position;
    scope->count=whole_domain?1:count;
    if (count) {
        scope->effects=malloc((size_t)count*sizeof *scope->effects);
        if (!scope->effects) rt_fatal("vk_gpa: write effects allocation failed");
        memcpy(scope->effects,effects,(size_t)count*sizeof *scope->effects);
        scope->effect_count=count;
    }
    if (scope->count) {
        scope->ranges=calloc(scope->count,sizeof *scope->ranges);
        if (!scope->ranges) rt_fatal("vk_gpa: writer allocation failed");
    }
    plat_mutex_lock(&gpa_lock);
    for (uint32_t i=0;i<scope->count;i++) {
        GpaWriteRange *r=&scope->ranges[i];
        r->lo=whole_domain?0:effects[i].addr;
        r->hi=whole_domain?UINT64_MAX:r->lo+effects[i].size;
        RcSourceRange range={1,r->lo,r->hi-r->lo};
        if (position.scene) rc_registry_write_begin_at(rc_registry_runtime(),range,RC_REGISTRY_BUFFER,position,&r->ticket);
        else rc_registry_write_begin(rc_registry_runtime(),range,RC_REGISTRY_BUFFER,&r->ticket);
    }
    int snapshot=scope->count!=0;
    if(whole_domain && position.scene) {
        GpaSceneManifest *m=scene_manifests;
        while(m && m->scene!=position.scene)m=m->next;
        if(m) {m->refs++;snapshot=0;writer_cost.manifest_reuses++;}
        else {
            m=calloc(1,sizeof *m);if(!m)rt_fatal("vk_gpa: scene manifest allocation failed");
            m->scene=position.scene;m->refs=1;m->next=scene_manifests;scene_manifests=m;writer_cost.manifests++;
        }
        scope->manifest=m;
    }
    // The first unknown scope snapshots current mappings; later scopes borrow the same conservative scene union.
    // A union may retain a mapping removed earlier in this scene, never omit one that this command could reach.
    // The last scope destroys it, so uncertainty cannot grow indefinitely across a long session.
    for (uint32_t i=snapshot?G.authority_head:0;i;i=G.authority[i].next) {
        writer_cost.mappings++;
        write_scope_mapping(scope,G.authority[i].lo,G.authority[i].hi,G.authority[i].cpu_visible,
                            G.authority[i].canonical_lo,G.authority[i].canonical_hi);
    }
    scope->next=write_scopes;write_scopes=scope;writer_cost.scopes++;
    if(++writer_cost.live>writer_cost.peak)writer_cost.peak=writer_cost.live;
    writer_cost.begin_ns+=plat_now_ns()-start;
    plat_mutex_unlock(&gpa_lock);
    return scope;
}
VkGpaWriteScope *vk_gpa_write_begin_at(const VkGpaEffectRange *ranges,uint32_t count,int complete,
                                      RcRegistryPosition position) {
    if (complete && count && !ranges) complete=0;
    for (uint32_t i=0;complete && i<count;i++)
        if (!ranges[i].size || ranges[i].size>UINT64_MAX-ranges[i].addr) complete=0;
    return write_scope_begin(complete?ranges:NULL,complete?count:0,!complete,position);
}
VkGpaWriteScope *vk_gpa_write_begin(void) {return vk_gpa_write_begin_at(NULL,0,0,(RcRegistryPosition){0});}
VkGpaWriteScope *vk_gpa_write_begin_ranges(const VkGpaEffectRange *ranges,uint32_t count) {
    return vk_gpa_write_begin_at(ranges,count,1,(RcRegistryPosition){0});
}
static void write_scope_end(VkGpaWriteScope *scope,uint64_t fence,int abandoned_execution) {
    if (!scope) return;
    uint64_t start=plat_now_ns();
    plat_mutex_lock(&gpa_lock);
    VkGpaWriteScope **at=&write_scopes;
    while (*at && *at!=scope) at=&(*at)->next;
    if (*at!=scope) rt_fatal("vk_gpa: write scope ended twice");
    *at=scope->next;
    for (uint32_t i=0;i<scope->count;i++) {
        GpaWriteRange *r=&scope->ranges[i];
        if (r->ticket.id) {
            if (fence) {
                if (rc_registry_write_submit(rc_registry_runtime(),r->ticket,fence)==RC_REGISTRY_OK) {
                    const GpaWriteRange *visibility=scope->manifest?&scope->manifest->uncertainty:r;
                    if(rc_registry_write_complete_ranges(rc_registry_runtime(),r->ticket,visibility->uncertain,visibility->count)!=RC_REGISTRY_OK)
                        rc_registry_write_complete(rc_registry_runtime(),r->ticket,0);
                } else rc_registry_write_abandon(rc_registry_runtime(),r->ticket,1);
                // Refusal retains full foreign authority with real completion provenance, not an ownerless pending ticket.
            } else rc_registry_write_abandon(rc_registry_runtime(),r->ticket,abandoned_execution);
        }
        free(r->uncertain);
    }
    if(scope->manifest && !--scope->manifest->refs) {
        GpaSceneManifest *m=scope->manifest,**link=&scene_manifests;
        while(*link && *link!=m)link=&(*link)->next;
        if(*link!=m)rt_fatal("vk_gpa: scene manifest ownership lost");
        *link=m->next;free(m->uncertainty.uncertain);free(m);
    }
    writer_cost.live--;writer_cost.end_ns+=plat_now_ns()-start;
    plat_mutex_unlock(&gpa_lock);
    vk_gpa_footprint_release(scope->footprint);
    free(scope->ranges);free(scope->effects);free(scope);
}
void vk_gpa_write_cancel(VkGpaWriteScope *scope) {write_scope_end(scope,0,0);}
void vk_gpa_write_abandon(VkGpaWriteScope *scope,int may_have_executed) {write_scope_end(scope,0,may_have_executed);}
void vk_gpa_write_complete(VkGpaWriteScope *scope,uint64_t fence) {
    if (!fence) rt_fatal("vk_gpa: completion requires a submission fence");
    write_scope_end(scope,fence,0);
}

static void put(uint32_t word, uint32_t v) {
    if (G.cpu[word] == v) return;
    if (!++G.topology) rt_fatal("vk_gpa: topology generation exhausted");
    G.page_changed[word / GPA_TABLE_PAGE_WORDS] = G.topology;
    G.cpu[word] = v;
    __atomic_store_n(&G.gpu[word], v, __ATOMIC_RELAXED);
}

static uint32_t page_word(uint64_t page, int alloc);
#include "vk_gpa_table_binding.inc"

int vk_gpa_wanted_ctx(const VkCtx *c) {
    static int knob = -1;
    if (knob < 0) {
        const char *e = cfg_get("NX2NAVI_GPA");
        knob = !(e && !strcmp(e, "0"));
    }
    return knob && c && c->has_buffer_device_address;
}

int vk_gpa_wanted(void) { return vk_gpa_wanted_ctx(vk_ctx()); }

uint64_t vk_gpa_device_address(VkBuffer b) {
    VkBufferDeviceAddressInfo ai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b};
    return b ? vkGetBufferDeviceAddress(vk_ctx()->device, &ai) : 0;
}

static void destroy_storage(VkCtx *c) {
    if (G.buf) {
        if (G.state > 0) vk_concrete_budget_buffer_destroy(BUDGET_GPA_TABLE, c->vma, G.buf, G.alloc);
        else resource_core_vma_destroy_buffer(c->vma, G.buf, G.alloc);
    }
    if (G.dummy) {
        if (G.state > 0) vk_concrete_budget_buffer_destroy(BUDGET_GPA_ZERO, c->vma, G.dummy, G.dummy_alloc);
        else resource_core_vma_destroy_buffer(c->vma, G.dummy, G.dummy_alloc);
    }
    if (G.scratch) {
        if (G.state > 0) vk_concrete_budget_buffer_destroy(BUDGET_GPA_SCRATCH, c->vma, G.scratch, G.scratch_alloc);
        else resource_core_vma_destroy_buffer(c->vma, G.scratch, G.scratch_alloc);
    }
    G.buf = G.dummy = G.scratch = VK_NULL_HANDLE;
    G.alloc = G.dummy_alloc = G.scratch_alloc = NULL;
    G.gpu = NULL;
    free(G.cpu); free(G.free_recs);
    G.cpu = G.free_recs = NULL;
    if (G.host_storage.token.ledger) {
        if (resource_core_budget_retire(&G.host_storage) != RC_ADMISSION_OK ||
            resource_core_budget_destroyed(&G.host_storage) != RC_ADMISSION_OK)
            rt_fatal("vk_gpa: host table budget retirement failed");
        const uint64_t host_bytes = (uint64_t)WORDS * sizeof *G.cpu + (uint64_t)RECS * sizeof *G.free_recs;
        vk_concrete_budget_note(BUDGET_GPA_HOST, BUDGET_RELEASED, host_bytes);
    }
}

static int create(void) {
    VkCtx *c = vk_ctx();
    if (!vk_gpa_wanted()) return 0;
    const uint64_t host_bytes = (uint64_t)WORDS * sizeof *G.cpu + (uint64_t)RECS * sizeof *G.free_recs;
    const RcAdmissionVector host = {.amount = {
        [RC_BUDGET_RAM] = host_bytes,
        [RC_BUDGET_COMMIT] = host_bytes,
    }};
    if (resource_core_budget_reserve(RC_BUDGET_BUFFER, 1, &host, &G.host_storage) != RC_ADMISSION_OK) return 0;
    G.cpu = calloc(WORDS, sizeof *G.cpu);
    G.free_recs = malloc(RECS * sizeof *G.free_recs);
    if (!G.cpu || !G.free_recs) {
        free(G.cpu); free(G.free_recs);
        G.cpu = NULL; G.free_recs = NULL;
        resource_core_budget_cancel(&G.host_storage);
        return 0;
    }
    if (resource_core_budget_materialize(&G.host_storage, &host) != RC_ADMISSION_OK)
        rt_fatal("vk_gpa: host table lost its shared budget reservation");
    vk_concrete_budget_note(BUDGET_GPA_HOST, BUDGET_MATERIALIZED, host_bytes);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)WORDS * 4,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VmaAllocationCreateInfo ai = {.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                  .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VmaAllocationInfo info;
    if (resource_core_vma_create_buffer(&(RcVmaRequest){.producer = RC_BUDGET_BUFFER, .required = 1}, c->vma, &bi, &ai, &G.buf, &G.alloc, &info, NULL) != VK_SUCCESS || !info.pMappedData) {
        rt_log("vk_gpa: the %.1f MiB table could not be allocated: global accesses through pointers read 0", WORDS * 4 / 1048576.0);
        goto failed;
    }
    G.gpu = info.pMappedData;
    memset((void *)G.gpu, 0, (size_t)WORDS * 4);
    VkBufferCreateInfo di = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VmaAllocationInfo dinfo;
    if (resource_core_vma_create_buffer(&(RcVmaRequest){.producer = RC_BUDGET_BUFFER, .required = 1}, c->vma, &di, &ai, &G.dummy, &G.dummy_alloc, &dinfo, NULL) != VK_SUCCESS || !dinfo.pMappedData) {
        rt_log("vk_gpa: the zero buffer could not be allocated");
        goto failed;
    }
    memset(dinfo.pMappedData, 0, 4096);
    VmaAllocationCreateInfo si = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (resource_core_vma_create_buffer(&(RcVmaRequest){.producer = RC_BUDGET_BUFFER, .required = 1}, c->vma, &di, &si, &G.scratch, &G.scratch_alloc, NULL, NULL) != VK_SUCCESS) {
        rt_log("vk_gpa: the scratch buffer could not be allocated");
        goto failed;
    }
    uint64_t z = vk_gpa_device_address(G.dummy), sc = vk_gpa_device_address(G.scratch);
    put(0, (uint32_t)z), put(1, (uint32_t)(z >> 32)), put(2, REC_WORD), put(3, (uint32_t)sc), put(4, (uint32_t)(sc >> 32));
    vk_concrete_budget_native(BUDGET_GPA_TABLE, G.alloc);
    vk_concrete_budget_native(BUDGET_GPA_ZERO, G.dummy_alloc);
    vk_concrete_budget_native(BUDGET_GPA_SCRATCH, G.scratch_alloc);
    G.nblocks = 1, G.nrec = 1;
    rt_log("vk_gpa: device address table on (%.1f MiB, %u blocks of 16 MiB, %u records)", WORDS * 4 / 1048576.0, BLOCKS, RECS);
    return 1;

failed:
    destroy_storage(c);
    return 0;
}

int vk_gpa_on(void) {
    if (__atomic_load_n(&G.state, __ATOMIC_ACQUIRE)) return G.state > 0;
    plat_mutex_lock(&gpa_lock);
    if (!G.state) __atomic_store_n(&G.state, create() ? 1 : -1, __ATOMIC_RELEASE);
    plat_mutex_unlock(&gpa_lock);
    return G.state > 0;
}

VkDescriptorBufferInfo vk_gpa_info(void) {
    if (!vk_gpa_on()) return (VkDescriptorBufferInfo){0};
    return (VkDescriptorBufferInfo){G.buf, 0, VK_WHOLE_SIZE};
}

// A block for L1 entry l1, 0 when none is left: the one the entry gave up and that still waits for the GPU (it maps
// nothing, and a shader that read the old entry finds the new pages in it), else a free one, else one never used.
static uint32_t block_take(uint32_t l1) {
    uint32_t blk = 0;
    for (uint32_t b = 1; G.blk_waiting && b < G.nblocks && !blk; b++)
        if (G.blk_wait[b] && G.blk_l1[b] == l1) blk = b;
    if (blk) G.blk_wait[blk] = 0, G.blk_waiting--;   // its callback finds it in use (blk_free_cb)
    else if (G.nfree_blk) blk = G.free_blks[--G.nfree_blk];
    else if (G.nblocks < BLOCKS) blk = G.nblocks++;
    else return 0;
    G.blk_l1[blk] = (uint16_t)l1;
    return blk;
}

// The L2 entry word of a page; 0 when its block does not exist and alloc is 0 or no block is left.
static uint32_t page_word(uint64_t page, int alloc) {
    uint64_t l1 = page >> 12;   // 4096 pages of 4 KiB per 16 MiB
    if (l1 >= L1_N) return 0;
    uint32_t blk = G.cpu[L1_WORD + l1];
    if (!blk) {
        if (!alloc || !(blk = block_take((uint32_t)l1))) return 0;
        put(L1_WORD + (uint32_t)l1, blk);
    }
    return L2_WORD + blk * L2_N + (uint32_t)(page & (L2_N - 1));
}

// Stores record r (0: none) in the L2 entry word w and keeps the page counts of its block and of the table.
static void page_put(uint32_t w, uint32_t r) {
    uint32_t blk = (w - L2_WORD) / L2_N, old = G.cpu[w];
    if (old == r) return;
    if (old && !G.pages_by_record[old]--) rt_fatal("vk_gpa: missing old mapped page");
    if (r) G.pages_by_record[r]++;
    if (!old && r) G.blk_pages[blk]++, G.mapped_pages++;
    else if (old && !r) G.blk_pages[blk]--, G.mapped_pages--;
    put(w, r);
}

static void blk_free_cb(void *arg) {
    uint32_t blk = (uint32_t)((uintptr_t)arg & 0xffff), gen = (uint32_t)((uintptr_t)arg >> 16);
    plat_mutex_lock(&gpa_lock);
    if (G.state > 0 && G.blk_wait[blk] && G.blk_gen[blk] == gen) {   // not taken back since (block_take)
        G.blk_wait[blk] = 0, G.blk_waiting--;
        G.free_blks[G.nfree_blk++] = (uint16_t)blk;
    }
    plat_mutex_unlock(&gpa_lock);
}

// After pages of [p0, p1) were unmapped: the blocks of that range that map nothing leave L1, and go back to the free
// list once the GPU finished the submissions issued until now and the one being recorded, as a record does.
static void blocks_release(uint64_t p0, uint64_t p1) {
    if (p1 <= p0) return;
    for (uint64_t l1 = p0 >> 12; l1 <= (p1 - 1) >> 12 && l1 < L1_N; l1++) {
        plat_mutex_lock(&gpa_lock);
        uint32_t blk = G.cpu[L1_WORD + l1], gen = 0;
        if (blk && !G.blk_pages[blk]) {
            put(L1_WORD + (uint32_t)l1, 0);
            G.blk_wait[blk] = 1, G.blk_waiting++, G.blk_returned++;
            gen = ++G.blk_gen[blk];
        } else {
            blk = 0;
        }
        plat_mutex_unlock(&gpa_lock);
        if (blk)
            vk_completion_add(vk_sync_issued() + 1, blk_free_cb, (void *)((uintptr_t)blk | (uintptr_t)gen << 16));
    }
}

// gpa_lock held: a page found no block. Pointers into it read the zero buffer until its buffer is mapped again.
static void out_of_blocks(uint64_t page) {
    if (!G.refused++)
        rt_log("vk_gpa: out of L2 blocks at %#llx (%u in use, %u waiting for the GPU): shaders read zeros through "
               "pointers into the pages left out", (unsigned long long)(page << PAGE_SHIFT),
               G.nblocks - 1 - G.nfree_blk - G.blk_waiting, G.blk_waiting);
}

static uint32_t rec_alloc(uint64_t delta, uint64_t twin) {
    uint32_t r;
    if (G.nfree) r = G.free_recs[--G.nfree];
    else if (G.nrec < RECS) r = G.nrec++;
    else return 0;
    // The record before any page names it: the page store below is ordered after these by the release fence.
    put(REC_WORD + r * REC_WORDS, (uint32_t)delta);
    put(REC_WORD + r * REC_WORDS + 1, (uint32_t)(delta >> 32));
    put(REC_WORD + r * REC_WORDS + 2, (uint32_t)twin);
    put(REC_WORD + r * REC_WORDS + 3, (uint32_t)(twin >> 32));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return r;
}

static void rec_free_cb(void *arg) {
    uint32_t r = (uint32_t)(uintptr_t)arg;
    plat_mutex_lock(&gpa_lock);
    if (G.authority[r].prev) G.authority[G.authority[r].prev].next = G.authority[r].next;
    else G.authority_head = G.authority[r].next;
    if (G.authority[r].next) G.authority[G.authority[r].next].prev = G.authority[r].prev;
    memset(&G.authority[r], 0, sizeof G.authority[r]);
    G.free_recs[G.nfree++] = r;
    plat_mutex_unlock(&gpa_lock);
}

uint32_t vk_gpa_map_alias(uint64_t lo, uint64_t hi, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence,
                          uint64_t canonical_lo, uint64_t canonical_hi, VkGpaSourceOwner source) {
    if (!vk_gpa_on() || !buf || hi <= lo) return 0;
    static int empty = -1;   // NX2NAVI_GPA_EMPTY=1: nothing is mapped, every access reads the zero buffer (diagnosis)
    if (empty < 0) { const char *e = cfg_get("NX2NAVI_GPA_EMPTY"); empty = e && !strcmp(e, "1"); }
    if (empty) return 0;
    uint64_t dev = vk_gpa_device_address(buf);
    if (!dev) return 0;
    // Pages the buffer holds whole: [lo, hi) rounded inwards (imports are aligned outwards, so this is all of them)
    uint64_t p0 = (lo + 4095) >> PAGE_SHIFT, p1 = hi >> PAGE_SHIFT;
    if (p1 <= p0) return 0;
    plat_mutex_lock(&gpa_lock);
    uint32_t r = rec_alloc(dev - buf_lo, dev - buf_lo);
    if (!r) {
        G.refused++;
        plat_mutex_unlock(&gpa_lock);
        if (G.refused == 1) rt_log("vk_gpa: out of records: a buffer at %#llx is not in the table", (unsigned long long)lo);
        return 0;
    }
    authority_map_alias(r, p0 << PAGE_SHIFT, p1 << PAGE_SHIFT, cpu_visible_after_fence, canonical_lo, canonical_hi, source);
    G.authority[r].buffer_base = buf_lo;
    for (uint64_t p = p0; p < p1; p++) {
        uint32_t w = page_word(p, 1);
        if (!w) {
            out_of_blocks(p);
            p |= L2_N - 1;   // the rest of this 16 MiB has no block either; the next range may have one
            continue;
        }
        page_put(w, r);
    }
    G.maps++;
    plat_mutex_unlock(&gpa_lock);
    return r;
}

uint32_t vk_gpa_map(uint64_t lo, uint64_t hi, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence, VkGpaSourceOwner source) {
    return vk_gpa_map_alias(lo, hi, buf, buf_lo, cpu_visible_after_fence, 0, 0, source);
}

void vk_gpa_unmap(uint64_t lo, uint64_t hi, uint32_t rec, uint32_t (*cover)(uint64_t page_addr)) {
    if (!rec || G.state <= 0) return;
    uint64_t p0 = (lo + 4095) >> PAGE_SHIFT, p1 = hi >> PAGE_SHIFT;
    plat_mutex_lock(&gpa_lock);
    for (uint64_t p = p0; p < p1; p++) {
        uint32_t w = page_word(p, 0);
        if (w && G.cpu[w] == rec) page_put(w, 0);
    }
    G.unmaps++;
    plat_mutex_unlock(&gpa_lock);
    // Pages another live buffer also holds whole (overlapping imports of the same guest memory) get its record back.
    if (cover) {
        for (uint64_t p = p0; p < p1; p++) {
            plat_mutex_lock(&gpa_lock);
            uint32_t w = page_word(p, 0), now = w ? G.cpu[w] : 0;
            plat_mutex_unlock(&gpa_lock);
            if (!w || now) continue;
            uint32_t other = cover(p << PAGE_SHIFT);
            if (!other || other == rec) continue;
            plat_mutex_lock(&gpa_lock);
            if (!G.cpu[w]) page_put(w, other);
            plat_mutex_unlock(&gpa_lock);
        }
    }
    blocks_release(p0, p1);   // after the cover: a block another buffer's pages went back into stays
    vk_completion_add(vk_sync_issued() + 1, rec_free_cb, (void *)(uintptr_t)rec);
}

void vk_gpa_clear(uint64_t lo, uint64_t hi) {
    if (G.state <= 0 || hi <= lo) return;
    uint64_t p0 = (lo + 4095) >> PAGE_SHIFT, p1 = hi >> PAGE_SHIFT;
    plat_mutex_lock(&gpa_lock);
    for (uint64_t p = p0; p < p1; p++) {
        uint32_t w = page_word(p, 0);
        if (w && G.cpu[w]) page_put(w, 0);
    }
    plat_mutex_unlock(&gpa_lock);
    blocks_release(p0, p1);
}

static uint32_t remap(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo, int keep_twin,
                      int cpu_visible_after_fence, VkGpaSourceOwner source) {
    if (!vk_gpa_on() || !buf) return old_rec;
    uint64_t dev = vk_gpa_device_address(buf);
    uint64_t p0 = (lo + 4095) >> PAGE_SHIFT, p1 = hi >> PAGE_SHIFT;
    plat_mutex_lock(&gpa_lock);
    // the twin: the buffer the pages named before (the pool's imported buffer), so writes reach guest memory too.
    // NX2NAVI_GPA_TWIN=0 (diagnosis): no twin, the writes go to the mirror alone, as before patch 0034.
    static int twins = -1;
    if (twins < 0) { const char *e = cfg_get("NX2NAVI_GPA_TWIN"); twins = !(e && !strcmp(e, "0")); }
    uint64_t twin = old_rec && twins && keep_twin ? (uint64_t)G.cpu[REC_WORD + old_rec * REC_WORDS] |
                                                        (uint64_t)G.cpu[REC_WORD + old_rec * REC_WORDS + 1] << 32
                                                  : dev - buf_lo;
    uint32_t r = dev ? rec_alloc(dev - buf_lo, twin) : 0;
    if (!r) { plat_mutex_unlock(&gpa_lock); return old_rec; }
    // A disabled twin invalidates the caller's imported-twin visibility proof.
    int visible = cpu_visible_after_fence && (!keep_twin || (old_rec && twins));
    if (old_rec && twins && keep_twin && (G.authority[old_rec].source.owner != source.owner ||
        G.authority[old_rec].source.kind != REGULAR_STORAGE_NATIVE_POOL))
        source = (VkGpaSourceOwner){0};
    authority_map(r, p0 << PAGE_SHIFT, p1 << PAGE_SHIFT, visible, source);
    G.authority[r].buffer_base = buf_lo;
    if (old_rec && twins && keep_twin && twin != dev - buf_lo) {
        G.authority[r].twin = G.authority[old_rec].source;
        G.authority[r].twin_base = G.authority[old_rec].buffer_base;
    }
    for (uint64_t p = p0; p < p1; p++) {
        uint32_t w = page_word(p, 1);
        if (!w) {
            out_of_blocks(p);
            p |= L2_N - 1;
            continue;
        }
        if (!G.cpu[w] || G.cpu[w] == old_rec) page_put(w, r);
    }
    plat_mutex_unlock(&gpa_lock);
    if (old_rec) vk_completion_add(vk_sync_issued() + 1, rec_free_cb, (void *)(uintptr_t)old_rec);
    return r;
}

uint32_t vk_gpa_remap(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence, VkGpaSourceOwner source) {
    return remap(lo, hi, old_rec, buf, buf_lo, 1, cpu_visible_after_fence, source);
}

uint32_t vk_gpa_remap_plain(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence, VkGpaSourceOwner source) {
    return remap(lo, hi, old_rec, buf, buf_lo, 0, cpu_visible_after_fence, source);
}

void vk_gpa_report(void) {
    if (G.state <= 0) return;
    plat_mutex_lock(&gpa_lock);
    rt_log("vk_gpa: %llu pages (%.0f MiB) mapped, %u of %u blocks in use (%u ever, %u waiting for the GPU, %llu given "
           "back), %u records in use, %llu maps, %llu unmaps, %llu refused",
           (unsigned long long)G.mapped_pages, G.mapped_pages * 4096.0 / 1048576.0,
           G.nblocks - 1 - G.nfree_blk - G.blk_waiting, BLOCKS - 1, G.nblocks - 1, G.blk_waiting,
           (unsigned long long)G.blk_returned, G.nrec - 1 - G.nfree, (unsigned long long)G.maps,
           (unsigned long long)G.unmaps, (unsigned long long)G.refused);
    plat_mutex_unlock(&gpa_lock);
}

void vk_gpa_shutdown(void) {
    VkCtx *c = vk_ctx();
    if (G.state <= 0 || !c) return;
    gpa_bindings_shutdown(c);
    destroy_storage(c);
    memset(&G, 0, sizeof G);
    G.state = -1;
}

// NX2NAVI_TRACE=perf "mem: sizes" (perf.c): device address table records and L2 blocks in use (those waiting for a
// fence included), against their fixed sizes (when they run out, shaders read zeros).
void vk_gpa_sizes(PerfSizes *s) {
    plat_mutex_lock(&gpa_lock);
    uint64_t recs = G.nrec > 1 + G.nfree ? G.nrec - 1 - G.nfree : 0;
    uint64_t blks = G.nblocks > 1 + G.nfree_blk + G.blk_waiting ? G.nblocks - 1 - G.nfree_blk - G.blk_waiting : 0;
    plat_mutex_unlock(&gpa_lock);
    perf_size(s, "device address records", recs, RECS, PERF_SIZE_NONE);
    perf_size(s, "device address blocks", blks, BLOCKS, PERF_SIZE_NONE);
}

void vk_gpa_effects_report(uint64_t frame) {
    plat_mutex_lock(&gpa_lock);
    rt_log("resource GPA effects: frame %llu scopes %llu mappings_visited %llu uncertainty_insertions %llu "
        "map_scope_joins %llu begin_ns %llu end_ns %llu live %u peak %u scene_manifests %llu manifest_reuses %llu",
        (unsigned long long)frame,(unsigned long long)writer_cost.scopes,(unsigned long long)writer_cost.mappings,
        (unsigned long long)writer_cost.uncertainty,(unsigned long long)writer_cost.map_joins,
        (unsigned long long)writer_cost.begin_ns,(unsigned long long)writer_cost.end_ns,writer_cost.live,writer_cost.peak,
        (unsigned long long)writer_cost.manifests,(unsigned long long)writer_cost.manifest_reuses);
    uint32_t live=writer_cost.live;memset(&writer_cost,0,sizeof writer_cost);writer_cost.live=writer_cost.peak=live;
    plat_mutex_unlock(&gpa_lock);
}
