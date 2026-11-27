#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "nvn_obj.h"
#include "nvn_pool_index.h"

typedef uintptr_t VkImage, VkImageView, VkBuffer, VkDeviceMemory;
typedef uint64_t VkDeviceSize;
typedef struct { VkDeviceMemory deviceMemory; VkDeviceSize offset, size; } VmaAllocationInfo;
typedef struct { VkDeviceSize size, alignment; } VkMemoryRequirements;
typedef void *VmaAllocation;
typedef int PlatRMutex, PlatOnce, PlatMutex;
#define PLAT_MUTEX_INIT 0
#define VK_NULL_HANDLE 0
enum { REC_VIEW, REC_IMAGE, REC_BUFFER, PLAT_ONCE_INIT };
#define NVN_VPOOL_PAGE UINT64_C(0x10000)
#define NVN_POOL_MAGIC MAGIC('P', 'O', 'O', 'L')

typedef struct {
    VkImage image;
    uint64_t addr;
    unsigned width, height, mirrored, format, type, usage, aspect, scale, skip, levels, layers, samples, gpu_owned, gone;
} VkTexImage;

#include "vk_native_custody.h"

static PlatRMutex cmd_lock;
static PlatOnce cmd_once = PLAT_ONCE_INIT;
static void cmd_init(void *ignored) { (void)ignored; }
static void plat_once(PlatOnce *once, void (*fn)(void *), void *ctx) {
    if (!*once) { *once = 1; fn(ctx); }
}
static void plat_rmutex_lock(PlatRMutex *mutex) { ++*mutex; }
static void plat_rmutex_unlock(PlatRMutex *mutex) { assert(*mutex); --*mutex; }
static void rt_fatal(const char *what, ...) { fputs(what, stderr); abort(); }
static void rt_log(const char *what, ...) { (void)what; }
static int pool_lock;
static void plat_mutex_lock_shared(int *lock) { assert(!*lock); ++*lock; }
static void plat_mutex_unlock_shared(int *lock) { assert(*lock == 1); --*lock; }
static void plat_mutex_lock(int *lock) { plat_mutex_lock_shared(lock); }
static void plat_mutex_unlock(int *lock) { plat_mutex_unlock_shared(lock); }
static void lock(void) {}
static void unlock(void) {}
static uint64_t current_fence, done_seq, reached;
static uint64_t vk_exec_recording_fence(void) { return current_fence; }
static uint64_t vk_sync_fence_done(void) { return reached; }

static unsigned compat_views, destroyed_count;
static uintptr_t destroyed_handles[8];
void vk_defer_view(VkImageView view) { assert(view); ++compat_views; }
static void vkDestroyImageView(int device, VkImageView view, void *alloc) {
    assert(device && !alloc && destroyed_count < 8);
    destroyed_handles[destroyed_count++] = view;
}
static void vkDestroyImage(int device, VkImage image, void *alloc) {
    vkDestroyImageView(device, image, alloc);
}
static void resource_core_vma_destroy_image(int vma, VkImage image, VmaAllocation alloc) {
    assert(alloc);
    vkDestroyImage(vma, image, NULL);
}
static void resource_core_vma_destroy_buffer(int vma, VkBuffer buf, VmaAllocation alloc) {
    resource_core_vma_destroy_image(vma, buf, alloc);
}
typedef struct { int device, timeline, vma; } VkCtx;
static void retire(VkCtx *ctx, int wait) { assert(ctx && !wait); }
static int npwait, ndead;
static void pool_wait_collect(uint64_t tl) { assert(0 && tl); }
static void vkGetSemaphoreCounterValue(int device, int timeline, uint64_t *tl) {
    assert(device && timeline);
    *tl = reached;
}
static uint64_t reclaim_pending_bytes;
static void rec_check_handle(int type, uint64_t handle, int phase, uint64_t fence, uint64_t done) {
    assert(type <= REC_BUFFER && handle && phase == 1 && done >= fence);
}
static void grow(void **arr, int *cap, size_t elem) {
    *cap = *cap ? *cap * 2 : 16;
    *arr = realloc(*arr, (size_t)*cap * elem);
    assert(*arr);
}

#include "vk_native_custody_memory.inc"

enum { DEAD_IMAGE = 1, DEAD_IMAGE_VMA, DEAD_VIEW, DEAD_BUFFER_VMA, DEAD_HOST };
typedef struct {
    int kind;
    uint64_t handle;
    VmaAllocation alloc;
    uint64_t seq, tl, reclaim_bytes;
    void (*destroyed)(void *);
    void *context;
    VkNativeImageHold *native;
} Dead;

static Dead *dead;
static void destroy_dead(VkCtx *c, const Dead *d) {
    if (d->native) {
        VkNativeRetiredView *view = d->native->views;
        while (view) {
            VkNativeRetiredView *next = view->next;
            rec_check_handle(REC_VIEW, (uint64_t)(uintptr_t)view->view, 1, d->tl, vk_sync_fence_done());
            vkDestroyImageView(c->device, view->view, NULL);
            free(view);
            view = next;
        }
        free(d->native);
    }
    switch (d->kind) {
    case DEAD_IMAGE: vkDestroyImage(c->device, (VkImage)(uintptr_t)d->handle, NULL); break;
    case DEAD_IMAGE_VMA: resource_core_vma_destroy_image(c->vma, (VkImage)(uintptr_t)d->handle, d->alloc); break;
    case DEAD_VIEW: vkDestroyImageView(c->device, (VkImageView)(uintptr_t)d->handle, NULL); break;
    case DEAD_BUFFER_VMA: resource_core_vma_destroy_buffer(c->vma, (VkBuffer)(uintptr_t)d->handle, d->alloc); break;
    }
    if (d->reclaim_bytes) __atomic_fetch_sub(&reclaim_pending_bytes, d->reclaim_bytes, __ATOMIC_RELEASE);
    if (d->destroyed) d->destroyed(d->context);
}
static void collect_locked_out(VkCtx *c, Dead **out, int *nout, int *cout) {
    retire(c, 0);
    uint64_t tl = 0;
    if (c->timeline) vkGetSemaphoreCounterValue(c->device, c->timeline, &tl);
    if (npwait) pool_wait_collect(tl);
    int k = 0;
    for (int i = 0; i < ndead; i++) {
        Dead *d = &dead[i];
        if (d->seq > done_seq || d->tl > tl || (d->native && d->native->uses)) { dead[k++] = *d; continue; }
        if (d->kind == DEAD_HOST) {   // not a Vulkan object: nothing for the recorder's handle check
            free((void *)(uintptr_t)d->handle);
            continue;
        }
        rec_check_handle(d->kind == DEAD_VIEW ? REC_VIEW : d->kind == DEAD_BUFFER_VMA ? REC_BUFFER : REC_IMAGE, d->handle, 1,
                         d->tl, tl);
        if (!out) { destroy_dead(c, d); continue; }
        if (*nout == *cout) grow((void **)out, cout, sizeof **out);
        (*out)[(*nout)++] = *d;
    }
    ndead = k;
}

typedef struct TextureMaterialInstance { uint64_t upload_sequence; } TextureMaterialInstance;
typedef struct TextureMaterialUse { TextureMaterialInstance *instance; } TextureMaterialUse;
typedef struct TextureUseNode { TextureMaterialUse use; struct TextureUseNode *next; } TextureUseNode;
typedef struct TextureUseBatch TextureUseBatch;
typedef struct { int unused; } RcLifetimeCompletion;
enum { TEXTURE_MATERIAL_GRAPHICS_DOMAIN = 1 };
static void content_collect(uint64_t target) { assert(target); }
static void texture_use_nodes_cancel(TextureUseNode *head) { assert(!head); }
static void texture_use_unlink(TextureUseNode *node) { assert(!node); }
static void texture_material_require(int result) { assert(!result); }
static int rc_lifetime_completion_add(RcLifetimeCompletion *done, unsigned domain, uint64_t fence) {
    assert(done && domain && fence);
    return 0;
}
static int texture_material_use_submit(TextureMaterialUse *use, uint64_t upload, RcLifetimeCompletion *done) {
    assert(!use && upload && done);
    return 0;
}
static int texture_material_use_complete(TextureMaterialUse *use, uint64_t upload, RcLifetimeCompletion *done) {
    return texture_material_use_submit(use, upload, done);
}
typedef struct Tex Tex;
typedef struct {
    int used, chas_view, finalized, has_view;
    uint32_t cgen;
    tex_t t;
    Tex *ce;
    view_t cview, v;
} TexSlot;
static TexSlot tslots[1] = {{.used = 1, .t = {.mem = (uint8_t *)0x8000, .serial = 11, .d.target = NVN_TEXTURE_TARGET_2D}}};
static int ntslots = 1;
static uint64_t sinfo[] = {13u << 16};
static uint32_t agen[1];
static int nvn_gpu_only(uintptr_t ptr) { return ptr >= 0x8000; }

enum { POOL_PHYS, POOL_VIRT };
typedef struct PoolRec PoolRec;
typedef struct { PoolRec *phys; uint64_t off; } VPage;
struct PoolRec {
    const pool_t *key;
    int kind;
    uint32_t flags;
    uint64_t lo, size;
    VmaAllocation alloc;
    RcBackingId placement_backing;
    RcBackingMapId placement_window;
    uint64_t placement_serial_cut;
    VkDeviceMemory placement_memory;
    VkDeviceSize placement_offset, placement_size;
    VPage *pt;
    uint64_t npages;
};
static pidx pool_index;
static uint64_t pool_gen, gpa_publications;
static RcBackingStore *placement_topology;
static PoolRec *phys_list[2];
static int nphys;
static uint64_t next_object_serial, sealed_through = UINT64_MAX;
RcRegistry *rc_registry_runtime(void);
int rc_registry_position_open(RcRegistry *r, RcRegistryPosition position) {
    (void)r; return position.ordinal <= sealed_through;
}
int vk_texture_image_live_locked(const VkTexImage *image) { return image->image != 0; }
static uint64_t nvn_object_serial_cut(void) { return next_object_serial; }
static void gpa_map_virtual(PoolRec *pool, uint64_t lo, uint64_t hi, PoolRec *physical, uint64_t off) {
    assert(pool_lock && lo >= pool->lo && hi <= pool->lo + pool->size);
    if (physical) assert(off + (hi - lo) <= physical->size);
    gpa_publications++;
}

typedef struct {                                           // NVNmappingRequest as main passes it (0x28 bytes)
    const NVNmemoryPool *physical_pool;                    // NULL unmaps
    int64_t physical_offset, virtual_offset;
    uint64_t size;
    int32_t storage_class;
    uint32_t padding;
} nvn_mapping_t;
static PoolRec *phys_find(const pool_t *key) {
    for (int i = 0; i < nphys; i++) if (phys_list[i]->key == key) return phys_list[i];
    return NULL;
}
static int placement_virtual_flags(uint32_t flags) {
    return flags == (NVN_MEMORY_POOL_FLAGS_VIRTUAL | NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE |
                     NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
}
static int placement_physical_flags(uint32_t flags) {
    return flags == (NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE |
                     NVN_MEMORY_POOL_FLAGS_CPU_CACHED | NVN_MEMORY_POOL_FLAGS_GPU_NO_ACCESS);
}
static int placement_pool_open(PoolRec *pool) {
    int window = pool->kind == POOL_VIRT && placement_virtual_flags(pool->flags);
    int backing = pool->kind == POOL_PHYS && placement_physical_flags(pool->flags);
    if (!window && !backing) return 1;
    if (!placement_topology)
        placement_topology = rc_backing_store_create((RcBackingConfig){4096, 4096, 65536, 1, 1});
    if (!placement_topology) return 0;
    if (window) {
        // Pool object storage can be reused. An older texture serial cannot name the new window.
        pool->placement_serial_cut = nvn_object_serial_cut();
        return rc_backing_map_create(placement_topology, pool->lo, pool->size,
                                     &pool->placement_window) == RC_BACKING_OK;
    }
    return rc_backing_create(placement_topology, pool->size, (uintptr_t)pool,
                             &pool->placement_backing) == RC_BACKING_OK;
}
static void placement_pool_close(PoolRec *pool) {
    if (pool->placement_window.id) {
        if (rc_backing_map_close(placement_topology, pool->placement_window) != RC_BACKING_OK)
            rt_fatal("vk: closing private image placement window");
        pool->placement_window = (RcBackingMapId){0};
    }
    if (pool->placement_backing.id) {
        uintptr_t provider = 0;
        if (rc_backing_finalize(placement_topology, pool->placement_backing) != RC_BACKING_OK ||
            rc_backing_reclaim(placement_topology, pool->placement_backing, &provider) != RC_BACKING_OK ||
            provider != (uintptr_t)pool)
            rt_fatal("vk: closing private image placement backing");
        pool->placement_backing = (RcBackingId){0};
    }
}typedef struct {
    PoolRec *physical;
    uint64_t offset, size, source;
} PreparedVirtualBinding;

// pool_lock exclusive. Resolve every live provider and range before changing the page table or its generations.
static int virtual_bindings_prepare(const PoolRec *pool, int count, const nvn_mapping_t *requests,
                                    PreparedVirtualBinding *prepared) {
    for (int i = 0; i < count; ++i) {
        const nvn_mapping_t *request = &requests[i];
        PoolRec *physical = request->physical_pool ? phys_find((const pool_t *)request->physical_pool) : NULL;
        const uint64_t offset = request->virtual_offset, size = request->size, source = request->physical_offset;
        if ((request->physical_pool && !physical) || request->virtual_offset < 0 || request->physical_offset < 0 || !size ||
            ((offset | size | source) & (NVN_VPOOL_PAGE - 1)) ||
            offset > pool->size || size > pool->size - offset ||
            (physical && (source > physical->size || size > physical->size - source))) return 0;
        prepared[i] = (PreparedVirtualBinding){physical, offset, size, source};
    }
    return 1;
}

static int placement_map_replace(const PoolRec *pool, int count, const PreparedVirtualBinding *prepared) {
    if (!pool->placement_window.id || !count) return 1;
    RcBackingReplace small[8];
    RcBackingReplace *changes = count <= 8 ? small : calloc((size_t)count, sizeof *changes);
    if (!changes) return 0;
    for (int i = 0; i < count; ++i) {
        const PreparedVirtualBinding *binding = &prepared[i];
        changes[i] = (RcBackingReplace){.address = pool->lo + binding->offset, .size = binding->size};
        if (binding->physical && binding->physical->placement_backing.id) {
            changes[i].backing = binding->physical->placement_backing;
            changes[i].offset = binding->source;
        }
    }
    RcBackingResult result = rc_backing_map_replace_many(placement_topology, pool->placement_window,
                                                       changes, (uint32_t)count);
    if (changes != small) free(changes);
    if (result != RC_BACKING_OK && result != RC_BACKING_CAPACITY && result != RC_BACKING_EXHAUSTED)
        rt_fatal("vk: validated private image topology publication failed (%d)", result);
    return result == RC_BACKING_OK;
}

static void virtual_bindings_publish(PoolRec *pool, int n, const PreparedVirtualBinding *prepared) {
    for (int i = 0; i < n; i++) {
        const PreparedVirtualBinding *binding = &prepared[i];
        PoolRec *ph = binding->physical;
        uint64_t first = binding->offset / NVN_VPOOL_PAGE, count = binding->size / NVN_VPOOL_PAGE;
        for (uint64_t k = 0; k < count; k++)
            pool->pt[first + k] = (VPage){ph, ph ? binding->source + k * NVN_VPOOL_PAGE : 0};
        uint64_t lo = pool->lo + binding->offset;
        gpa_map_virtual(pool, lo, lo + binding->size, ph, binding->source);
    }
    if (n) __atomic_add_fetch(&pool_gen, 1, __ATOMIC_RELEASE);
}

int vk_pool_map_virtual(pool_t *v, int n, const void *requests) {
    if (n < 0 || (n && !requests)) return 0;
    PreparedVirtualBinding small[8];
    PreparedVirtualBinding *prepared = n <= 8 ? small : calloc((size_t)n, sizeof *prepared);
    if (!prepared) return 0;
    plat_mutex_lock(&pool_lock);
    const pidx_ent *e = pidx_find(&pool_index, (uintptr_t)v->mem, 0);
    PoolRec *r = e && e->key == v ? e->buf : NULL;
    int ok = r && r->kind == POOL_VIRT && virtual_bindings_prepare(r, n, requests, prepared) &&
             placement_map_replace(r, n, prepared);
    if (ok) virtual_bindings_publish(r, n, prepared);
    plat_mutex_unlock(&pool_lock);
    if (prepared != small) free(prepared);
    if (!ok) rt_log("vk: MapVirtual on pool %p refused without changing mappings", (void *)v->mem);
    return ok;
}

static VkNativeMappingResult native_mapping_locked(const tex_t *texture, VkNativeMapping *result) {
    const uint64_t address = (uintptr_t)texture->mem, size = texture->L.size, offset = texture->off;
    const pidx_ent *entry = pidx_find(&pool_index, address, size);
    const PoolRec *window = entry ? entry->buf : NULL;
    if (!window || !window->placement_window.id || window->key != texture->pool ||
        window->flags != texture->pool_flags) return VK_NATIVE_MAP_WINDOW;
    if (texture->serial <= window->placement_serial_cut) return VK_NATIVE_MAP_SERIAL;
    if (address - window->lo != offset) return VK_NATIVE_MAP_OFFSET;
    RcInterval interval;
    uint32_t count;
    if (rc_backing_map_intervals(placement_topology, window->placement_window, address, size,
                                 &interval, 1, &count) != RC_BACKING_OK || !count || !interval.mapping)
        return VK_NATIVE_MAP_HOLE;
    if (interval.range.size != size) return VK_NATIVE_MAP_SPAN;
    RcBackingRun run;
    if (rc_backing_map_runs(placement_topology, window->placement_window, address,
                            &run, 1, &count) != RC_BACKING_OK || !count || !run.provider)
        return VK_NATIVE_MAP_PHYSICAL;
    const PoolRec *physical = (const PoolRec *)run.provider;
    if (physical->placement_backing.id != interval.range.backing || run.range.backing != interval.range.backing ||
        run.range.offset != interval.range.offset || run.range.size < size || !physical->alloc ||
        !placement_physical_flags(physical->flags)) return VK_NATIVE_MAP_PHYSICAL;
    *result = (VkNativeMapping){.interval = interval, .window = window->placement_window.id,
        .texture_serial_cut = window->placement_serial_cut, .virtual_offset = offset,
        .virtual_pool = window->key, .physical_pool = physical->key,
        .virtual_flags = window->flags, .physical_flags = physical->flags,
        .pool_memory = physical->placement_memory, .pool_offset = physical->placement_offset,
        .pool_size = physical->placement_size};
    return VK_NATIVE_MAP_OK;
}
VkNativeMappingResult vk_native_mapping_probe(const tex_t *texture, VkNativeMapping *result) {
    *result = (VkNativeMapping){0};
    if (!placement_virtual_flags(texture->pool_flags)) return VK_NATIVE_MAP_FLAGS;
    if (!texture->pool || !texture->serial || !nvn_gpu_only((uintptr_t)texture->mem) || texture->off < 0 ||
        !texture->L.size) return VK_NATIVE_MAP_TEXTURE;
    plat_mutex_lock_shared(&pool_lock);
    VkNativeMappingResult status = native_mapping_locked(texture, result);
    plat_mutex_unlock_shared(&pool_lock);
    return status;
}uint64_t vk_native_effect_topology(void) {
    return __atomic_load_n(&pool_gen, __ATOMIC_ACQUIRE);
}
static void native_effect_extent(VkNativeEffectSet *set, RcSourceRange range, VkImage image, uint32_t slot) {
    if (!rc_range_valid(range)) { set->unknown = 1; return; }
    for (uint32_t i = 0; i < set->count;) {
        const VkNativeEffectExtent *old = &set->extents[i];
        if (old->image != image || old->slot != slot || old->range.backing != range.backing ||
            old->range.offset + old->range.size < range.offset || range.offset + range.size < old->range.offset) {
            ++i;
            continue;
        }
        uint64_t end = range.offset + range.size, old_end = old->range.offset + old->range.size;
        if (old_end > end) end = old_end;
        if (old->range.offset < range.offset) range.offset = old->range.offset;
        range.size = end - range.offset;
        set->extents[i] = set->extents[--set->count];
        i = 0; // A merged span can now meet a previously separate interval.
    }
    if (set->count == VK_NATIVE_EFFECT_EXTENTS) { set->unknown = 1; return; }
    set->extents[set->count++] = (VkNativeEffectExtent){range, image, slot};
}
void vk_native_effect_note(VkNativeEffectSet *set, uint64_t addr, uint64_t size, VkImage image, uint32_t slot) {
    if (set->unknown || !size) return;
    if (size > UINT64_MAX - addr || (!addr && size == UINT64_MAX)) { set->unknown = 1; return; }
    uint64_t end = addr + size;
    plat_mutex_lock_shared(&pool_lock);
    if (set->topology != vk_native_effect_topology()) set->unknown = 1;
    // Follow all intersecting NVN windows. Compatibility virtual aliases can reach a tracked physical
    // provider even when their own flags exclude native placement of a texture in that window.
    for (int i = pidx_upper(&pool_index, end - 1) - 1;
         !set->unknown && i >= 0 && pool_index.maxhi[i] > addr; --i) {
        const PoolRec *pool = pool_index.e[i].buf;
        uint64_t lo = addr > pool->lo ? addr : pool->lo;
        uint64_t hi = end < pool->lo + pool->size ? end : pool->lo + pool->size;
        if (lo >= hi) continue;
        if (pool->placement_backing.id) {
            native_effect_extent(set, (RcSourceRange){pool->placement_backing.id, lo - pool->lo, hi - lo}, image, slot);
        } else if (pool->kind == POOL_VIRT) {
            uint64_t relative = lo - pool->lo, limit = hi - pool->lo;
            while (relative < limit && !set->unknown) {
                uint64_t page = relative / NVN_VPOOL_PAGE;
                if (page >= pool->npages) break;
                uint64_t start = page * NVN_VPOOL_PAGE, stop = start + NVN_VPOOL_PAGE;
                if (stop > limit) stop = limit;
                const VPage *mapped = &pool->pt[page];
                if (mapped->phys && mapped->phys->placement_backing.id)
                    native_effect_extent(set, (RcSourceRange){mapped->phys->placement_backing.id,
                        mapped->off + relative - start, stop - relative}, image, slot);
                relative = stop;
            }
        }
    }
    plat_mutex_unlock_shared(&pool_lock);
}
#include "vk_native_effect_history.inc"

static int native_placement_independent(const VkNativeMapping *original, const VmaAllocationInfo *allocation,
                                       const VkMemoryRequirements *requirements) {
    if (!original->interval.mapping || !original->pool_memory || !allocation->deviceMemory ||
        !requirements->size || !requirements->alignment || allocation->offset % requirements->alignment ||
        requirements->size > allocation->size) return 0;
    if (allocation->deviceMemory != original->pool_memory) return 1;
    const VkDeviceSize offset = allocation->offset, pool_offset = original->pool_offset;
    return (offset < pool_offset && requirements->size <= pool_offset - offset) ||
           (offset >= pool_offset && original->pool_size <= offset - pool_offset);
}
enum { TEXTURE_USE_BUCKETS = 256, TEXTURE_IMAGE_BUCKETS = 4096,
       TEXTURE_USE_LIMIT = 262144, TEXTURE_BATCH_LIMIT = 8192, TEXTURE_PUBLICATION_LIMIT = 4096 };
enum { TEXTURE_BATCH_RECORDING, TEXTURE_BATCH_SEALED, TEXTURE_BATCH_HANDED, TEXTURE_BATCH_ABANDONED };

typedef struct TextureNativeUse {
    VkNativeImageHold *hold;
    struct TextureNativeUse *next;
} TextureNativeUse;

struct TextureUseBatch {
    uint64_t id, fence, upload_submitted;
    uint32_t handover;
    TextureUseNode *head, *buckets[TEXTURE_USE_BUCKETS];
    TextureNativeUse *native;
    struct TextureUseBatch *next, *active_next;
};
static struct {
    TextureMaterialInstance *images[TEXTURE_IMAGE_BUCKETS];
    TextureUseBatch *active[TEXTURE_USE_BUCKETS], *sealed_head, *sealed_tail;
    uint64_t next_batch, completed, upload_completed;
    uint32_t nodes, batches, publications, native_nodes;
} texture_uses;

static unsigned texture_use_hash(uint64_t value, unsigned mask) {
    value ^= value >> 33; value *= UINT64_C(0xff51afd7ed558ccd); value ^= value >> 33;
    return (unsigned)value & mask;
}
static TextureUseBatch *texture_use_active(uint64_t fence, int create) {
    if (!fence) return NULL; // A guest query outside an actual replay recording is not a scene consumer.
    unsigned at = texture_use_hash(fence, TEXTURE_USE_BUCKETS - 1);
    for (TextureUseBatch *p = texture_uses.active[at]; p; p = p->active_next)
        if (p->fence == fence) return p;
    if (!create) return NULL;
    if (texture_uses.batches == TEXTURE_BATCH_LIMIT || texture_uses.next_batch == UINT64_MAX)
        rt_fatal("vk: recorded material-batch capacity exhausted");
    TextureUseBatch *batch = calloc(1, sizeof *batch);
    if (!batch) rt_fatal("vk: allocating recorded material batch");
    batch->id = ++texture_uses.next_batch; batch->fence = fence;
    batch->active_next = texture_uses.active[at]; texture_uses.active[at] = batch;
    texture_uses.batches++;
    return batch;
}
static void texture_use_active_remove(TextureUseBatch *batch) {
    TextureUseBatch **link = &texture_uses.active[texture_use_hash(batch->fence, TEXTURE_USE_BUCKETS - 1)];
    while (*link && *link != batch) link = &(*link)->active_next;
    if (!*link) rt_fatal("vk: missing recording material batch");
    *link = batch->active_next; batch->active_next = NULL;
}
static VkNativeImageHold *texture_native_use(const tex_t *texture, VkImage image, uint64_t *batch_id,
                                            int mapped_only, VkNativeMappingQualification *qualification) {
    if (!vk_exec_recording_fence() || texture->d.target != NVN_TEXTURE_TARGET_2D ||
        !nvn_gpu_only((uintptr_t)texture->mem)) return NULL;
    VkNativeMapping mapping;
    VkNativeMappingResult status = vk_native_mapping_probe(texture, &mapping);
    if (status != VK_NATIVE_MAP_OK && mapped_only) return NULL;
    if (qualification) *qualification = (VkNativeMappingQualification){.result = status, .pool = texture->pool,
        .flags = texture->pool_flags, .serial = texture->serial, .address = (uintptr_t)texture->mem,
        .offset = texture->off, .size = texture->L.size};
    VkNativeImageHold *hold = vk_native_image_acquire_mapping(image, &mapping, qualification);
    if (!hold) return NULL;
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
    TextureNativeUse *use = batch->native;
    while (use && use->hold != hold) use = use->next;
    if (use) vk_native_image_release(hold);
    else {
        if (texture_uses.native_nodes == TEXTURE_USE_LIMIT)
            rt_fatal("vk: recorded native image use capacity exhausted");
        use = malloc(sizeof *use);
        if (!use) rt_fatal("vk: allocating recorded native image use");
        *use = (TextureNativeUse){hold, batch->native};
        batch->native = use;
        texture_uses.native_nodes++;
    }
    *batch_id = batch->id;
    return hold;
}
VkNativeImageHold *vk_texture_native_use_locked(int id, VkImage image, uint64_t *registration,
                                                uint64_t *serial, uint64_t *batch_id,
                                                VkNativeMappingQualification *qualification) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return NULL;
    const TexSlot *slot = &tslots[id];
    VkNativeImageHold *hold = texture_native_use(&slot->t, image, batch_id, 0, qualification);
    if (hold) {
        *registration = sinfo[id] >> 16;
        *serial = slot->t.serial;
    }
    return hold;
}
void vk_texture_native_clear(const tex_t *texture, VkImage image, uint64_t fence, RcRegistryPosition at) {
    if (!rc_registry_position_valid(at) || fence != vk_exec_recording_fence()) return;
    lock();
    VkNativeImageIssue clear = {.position = at, .fence = fence};
    VkNativeImageHold *hold = texture_native_use(texture, image, &clear.batch, 1, NULL);
    if (hold) vk_native_image_guest_clear(hold, &clear);
    unlock();
}
static void texture_native_uses_release(TextureUseBatch *batch) {
    for (TextureNativeUse *use = batch->native; use;) {
        TextureNativeUse *next = use->next;
        vk_native_image_release(use->hold);
        free(use);
        texture_uses.native_nodes--;
        use = next;
    }
}
int vk_texture_native_content_active_locked(uint64_t fence) {
    TextureUseBatch *batch = texture_use_active(fence, 0);
    for (const TextureNativeUse *use = batch ? batch->native : NULL; use; use = use->next) {
        VkNativeImageFact fact;
        if (vk_native_image_fact(use->hold, &fact, NULL) && fact.content_image.image && fact.producer.batch == batch->id)
            return 1;
    }
    return 0;
}
int vk_texture_native_content_select_locked(int id, RcRegistryPosition read, uint64_t fence,
                                            VkNativeImageFact *selected, view_t *view, int *has_view,
                                            VkNativeEffectResult *status) {
    *status = VK_NATIVE_EFFECT_NO_EXACT_WRITER;
    if (id < 0 || id >= ntslots || !tslots[id].used || !rc_registry_position_valid(read) || (read.ordinal & 1)) return 0;
    TextureUseBatch *batch = texture_use_active(fence, 0);
    if (!batch || !batch->native) return 0;
    const TexSlot *slot = &tslots[id];
    const tex_t *texture = &slot->t;
    VkNativeMapping current;
    if (!vk_native_mapping_capture(texture, &current)) return 0;
    *view = slot->v;
    *has_view = slot->has_view;
    if (*has_view && ((view->set_format && view->format != texture->d.format) ||
        (view->set_target && view->target != NVN_TEXTURE_TARGET_2D) ||
        (view->set_levels && (view->base_level || view->nlevels != 1)) ||
        (view->set_layers && (view->min_layer || view->nlayers != 1)))) return 0;
    int found = 0;
    for (const TextureNativeUse *use = batch->native; use; use = use->next) {
        VkNativeImageFact fact;
        if (!vk_native_image_fact(use->hold, &fact, NULL) || !fact.content_image.image || fact.content_image.gone ||
            fact.content_serial != texture->serial || fact.producer.batch != batch->id || fact.producer.fence != fence ||
            fact.content_image.width != texture->d.width || fact.content_image.height != texture->d.height ||
            !vk_native_mapping_equal(&current, &fact.placement.original) ||
            rc_registry_position_compare(fact.producer.position, fact.last_effect) != 0 ||
            rc_registry_position_compare(fact.producer.position, read) >= 0 ||
            !vk_texture_image_live_locked(&fact.content_image)) continue;
        RcRegistryPosition seed = fact.producer_clear.position, written = fact.producer.position, end = read;
        seed.ordinal |= 1;
        written.ordinal |= 1;
        end.ordinal |= 1;
        *status = vk_native_effect_check(current.interval.range, seed, end, written,
                                         fact.content_image.image, fact.content_slot);
        if (found) *status = VK_NATIVE_EFFECT_CONFLICT;
        if (*status != VK_NATIVE_EFFECT_READY) return 0;
        *selected = fact;
        found = 1;
    }
    return found;
}
TextureUseBatch *vk_texture_uses_seal(uint64_t fence, uint64_t upload_submitted) {
    lock();
    TextureUseBatch *batch = texture_use_active(fence, 0);
    if (batch) {
        texture_use_active_remove(batch);
        // Every upload needed by this closed recording must actually precede its scene queue hand-over.
        for (TextureUseNode *p = batch->head; p; p = p->next)
            if (p->use.instance->upload_sequence > upload_submitted)
                rt_fatal("vk: scene material upload was not submitted before its consumer");
        batch->upload_submitted = upload_submitted;
        __atomic_store_n(&batch->handover, TEXTURE_BATCH_SEALED, __ATOMIC_RELEASE);
        if (texture_uses.sealed_tail) texture_uses.sealed_tail->next = batch;
        else texture_uses.sealed_head = batch;
        texture_uses.sealed_tail = batch;
    }
    unlock();
    return batch;
}
void vk_texture_uses_handed(TextureUseBatch *batch) {
    if (!batch) return;
    uint32_t expected = TEXTURE_BATCH_SEALED;
    if (!__atomic_compare_exchange_n(&batch->handover, &expected, TEXTURE_BATCH_HANDED, 0,
                                     __ATOMIC_RELEASE, __ATOMIC_RELAXED)) abort();
}
void vk_texture_uses_abandon(TextureUseBatch *batch) {
    if (!batch) return;
    uint32_t expected = TEXTURE_BATCH_SEALED;
    if (!__atomic_compare_exchange_n(&batch->handover, &expected, TEXTURE_BATCH_ABANDONED, 0,
                                     __ATOMIC_RELEASE, __ATOMIC_RELAXED)) abort();
}
void vk_texture_uses_cancel(uint64_t fence) {
    lock();
    TextureUseBatch *batch = texture_use_active(fence, 0);
    if (batch) {
        texture_use_active_remove(batch);
        texture_use_nodes_cancel(batch->head);
        texture_native_uses_release(batch); free(batch); texture_uses.batches--;
    }
    unlock();
}
static void texture_use_completed_locked(void) {
    TextureUseBatch **link = &texture_uses.sealed_head;
    while (*link) {
        TextureUseBatch *batch = *link;
        uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
        if (state != TEXTURE_BATCH_ABANDONED &&
            (state != TEXTURE_BATCH_HANDED || batch->fence > texture_uses.completed)) break;
        if (state == TEXTURE_BATCH_ABANDONED) texture_use_nodes_cancel(batch->head);
        else {
            RcLifetimeCompletion done = {0};
            texture_material_require(rc_lifetime_completion_add(&done, TEXTURE_MATERIAL_GRAPHICS_DOMAIN, batch->fence));
            for (TextureUseNode *p = batch->head; p;) {
                TextureUseNode *next = p->next;
                texture_use_unlink(p);
                texture_material_require(texture_material_use_submit(&p->use, batch->upload_submitted, &done));
                texture_material_require(texture_material_use_complete(&p->use, texture_uses.upload_completed, &done));
                free(p); texture_uses.nodes--; p = next;
            }
        }
        *link = batch->next;
        texture_native_uses_release(batch); free(batch); texture_uses.batches--;
    }
    if (!texture_uses.sealed_head) texture_uses.sealed_tail = NULL;
}
void vk_texture_uses_complete(uint64_t fence, uint64_t upload_completed) {
    lock();
    if (fence > texture_uses.completed) texture_uses.completed = fence;
    if (upload_completed > texture_uses.upload_completed) texture_uses.upload_completed = upload_completed;
    texture_use_completed_locked();
    content_collect(64);
    unlock();
}
void vk_texture_uses_cancel_unsubmitted(uint64_t last_handed) {
    lock();
    for (unsigned i = 0; i < TEXTURE_USE_BUCKETS; ++i) {
        TextureUseBatch **link = &texture_uses.active[i];
        while (*link) {
            TextureUseBatch *batch = *link;
            if (batch->fence <= last_handed) { link = &batch->active_next; continue; }
            *link = batch->active_next;
            texture_use_nodes_cancel(batch->head);
            texture_native_uses_release(batch); free(batch); texture_uses.batches--;
        }
    }
    // The queue has already detached its abandoned pointers. Earlier handed work may still be in flight, so
    // remove only canceled batches rather than advancing the normal completion frontier across that work.
    TextureUseBatch **link = &texture_uses.sealed_head, *tail = NULL;
    while (*link) {
        TextureUseBatch *batch = *link;
        if (__atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE) != TEXTURE_BATCH_ABANDONED) {
            tail = batch; link = &batch->next; continue;
        }
        *link = batch->next;
        texture_use_nodes_cancel(batch->head);
        texture_native_uses_release(batch); free(batch); texture_uses.batches--;
    }
    texture_uses.sealed_tail = tail;
    content_collect(64);
    unlock();
}
void vk_texture_uses_shutdown(void) {
    lock();
    texture_use_completed_locked();
    if (texture_uses.sealed_head) rt_fatal("vk: material scene uses remain pending at healthy shutdown");
    for (unsigned i = 0; i < TEXTURE_USE_BUCKETS; ++i) {
        TextureUseBatch *batch = texture_uses.active[i];
        while (batch) {
            TextureUseBatch *next = batch->active_next;
            texture_use_nodes_cancel(batch->head);
            texture_native_uses_release(batch); free(batch); texture_uses.batches--; batch = next;
        }
        texture_uses.active[i] = NULL;
    }
    content_collect(UINT64_MAX);
    unlock();
}

typedef struct { uintptr_t x[32]; } Cpu;
typedef struct {
    const char *name;
    int (*pool_init)(pool_t *);
    int (*pool_map_virtual)(pool_t *, int, const void *);
} GfxBackend;
static int mock_pool_init(pool_t *);
static const GfxBackend *gfx_backend(void) {
    static const GfxBackend backend = {"fixture", mock_pool_init, vk_pool_map_virtual};
    return &backend;
}
static void *arg_p(Cpu *c, int i) { return (void *)c->x[i]; }
static uint64_t arg_x(Cpu *c, int i) { return c->x[i]; }
static void ret_x(Cpu *c, uint64_t result) { c->x[0] = result; }
enum { NVN_BLOCKING_EXTRACTED = 0 };
#define NVN_BLOCKING() ((void)NVN_BLOCKING_EXTRACTED)
#define NVN_LOG(...) ((void)0)
static pidx guest_pool_index;
static uint64_t next_guest_window;
static uint64_t released_window;
static unsigned forgot_motion;
static int pool_place(pool_t *p) {
    p->mem = (void *)(uintptr_t)next_guest_window;
    p->span = p->size;
    return next_guest_window != 0;
}
static void gva_free(uint64_t address) { released_window = address; }
static void motion_owner_forget_range(uint64_t address, uint64_t size) { assert(address && size); forgot_motion++; }

typedef struct {
    const pool_t *key, *setup;
} PoolInitialization;
static _Thread_local const PoolInitialization *pool_initialization;

const pool_t *nvn_pool_setup_for(const pool_t *key) {
    return pool_initialization && pool_initialization->key == key ? pool_initialization->setup : key;
}

static int pool_setup_backend(pool_t *key, const pool_t *setup) {
    const PoolInitialization next = {key, setup}, *prior = pool_initialization;
    pool_initialization = &next;
    int ready = gfx_backend()->pool_init(key);
    pool_initialization = prior;
    return ready;
}

static int pool_gpu_visible(const pool_t *o) { return !(o->flags & NVN_MEMORY_POOL_FLAGS_GPU_NO_ACCESS); }
static void pool_publish(pool_t *key, const pool_t *setup) {
    uintptr_t lo = (uintptr_t)setup->mem;
    pidx_ent entry = {.lo = lo, .hi = lo + setup->size, .base = lo, .gpu = lo, .key = key};
    plat_mutex_lock(&pool_lock);
    pidx_remove(&guest_pool_index, key, NULL);
    *key = *setup;
    int ok = !pool_gpu_visible(key) || pidx_insert(&guest_pool_index, &entry);
    plat_mutex_unlock(&pool_lock);
    if (!ok) rt_fatal("nvn: out of memory for the pool index");
}
static int check_request(const pool_t *v, const nvn_mapping_t *r, int i) {
    uint64_t end = (uint64_t)r->virtual_offset + r->size;
    if (r->virtual_offset < 0 || r->physical_offset < 0 || !r->size) {
        rt_log("nvn: MapVirtual request %d has a negative or empty range", i);
        return 0;
    }
    if (((uint64_t)r->virtual_offset | (uint64_t)r->physical_offset | r->size) % NVN_VPOOL_PAGE) {
        rt_log("nvn: MapVirtual request %d not 64 KiB aligned (v %#llx p %#llx n %#llx)", i,
               (unsigned long long)r->virtual_offset, (unsigned long long)r->physical_offset, (unsigned long long)r->size);
        return 0;
    }
    if (end < r->size || end > v->size) {
        rt_log("nvn: MapVirtual request %d exceeds the virtual pool (%#llx > %#llx)", i, (unsigned long long)end,
               (unsigned long long)v->size);
        return 0;
    }
    if (!r->physical_pool) return 1;   // unmap
    const pool_t *p = (const pool_t *)(const void *)r->physical_pool;
    if (p->magic != NVN_POOL_MAGIC || !(p->flags & NVN_MEMORY_POOL_FLAGS_PHYSICAL)) {
        rt_log("nvn: MapVirtual request %d source %p is not a physical pool", i, (const void *)p);
        return 0;
    }
    uint64_t pend = (uint64_t)r->physical_offset + r->size;
    if (pend < r->size || pend > p->size) {
        rt_log("nvn: MapVirtual request %d exceeds the physical pool (%#llx > %#llx)", i, (unsigned long long)pend,
               (unsigned long long)p->size);
        return 0;
    }
    return 1;
}
static void nvnMemoryPoolInitialize(Cpu *c) {
    NVN_BLOCKING();
    pool_t *o = arg_p(c, 0);
    const pool_builder_t *s = arg_p(c, 1);
    int replacing = o->magic == NVN_POOL_MAGIC;
    uint64_t old_address = replacing ? (uintptr_t)o->mem : 0;
    uint64_t old_size = replacing ? o->size : 0;
    pool_t setup = {.magic = NVN_POOL_MAGIC, .flags = s->flags, .mem = s->mem, .game_mem = s->mem, .size = s->size};
    int ok = pool_place(&setup);
    if (ok && !setup.mem) {
        rt_log("nvn: MemoryPoolInitialize: pool without storage, flags %#x size %#llx", setup.flags,
               (unsigned long long)setup.size);
        ok = 0;
    }
    if (ok && !pool_setup_backend(o, &setup)) {
        rt_log("nvn: MemoryPoolInitialize: the %s back end refused pool %p (flags %#x, size %#llx)", gfx_backend()->name,
               (void *)setup.mem, setup.flags, (unsigned long long)setup.size);
        ok = 0;
    }
    if (ok) {
        if (replacing) motion_owner_forget_range(old_address, old_size);
        pool_publish(o, &setup);
        if (nvn_gpu_only(old_address)) gva_free(old_address);
    } else {
        if (setup.span && nvn_gpu_only((uintptr_t)setup.mem)) gva_free((uintptr_t)setup.mem);
        if (!replacing) {
            setup.magic = 0;
            *o = setup;
        }
    }
    NVN_LOG("MemoryPool %p mem %p size %#llx flags %#x storage %p%s", (void *)o, (void *)setup.mem,
            (unsigned long long)setup.size, setup.flags, (void *)setup.game_mem, ok ? "" : " failed");
    ret_x(c, ok);
}
static void nvnMemoryPoolMapVirtual(Cpu *c) {
    NVN_BLOCKING();   // as nvnMemoryPoolInitialize
    pool_t *v = arg_p(c, 0);
    int n = (int)arg_x(c, 1);
    const nvn_mapping_t *r = arg_p(c, 2);
    if (v->magic != NVN_POOL_MAGIC || !(v->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || !v->mem) {
        rt_log("nvn: MapVirtual target %p is not a virtual pool", (void *)v);
        ret_x(c, 0);
        return;
    }
    if (n < 0 || (n && !r)) { rt_log("nvn: MapVirtual with %d requests at %p", n, (const void *)r); ret_x(c, 0); return; }
    for (int i = 0; i < n; i++)
        if (!check_request(v, &r[i], i)) { ret_x(c, 0); return; }
    if (!gfx_backend()->pool_map_virtual(v, n, r)) { ret_x(c, 0); return; }
    if (n) motion_owner_forget_range((uint64_t)(uintptr_t)v->mem, v->size);
    NVN_LOG("MapVirtual pool %p, %d requests", (void *)v->mem, n);
    ret_x(c, 1);
}

static int backend_refuse;
static uint8_t *backend_old, *backend_staged;
static int mock_pool_init(pool_t *key) {
    const pool_t *setup = nvn_pool_setup_for(key);
    assert(setup != key && setup->magic == NVN_POOL_MAGIC);
    backend_old = key->mem;
    backend_staged = setup->mem;
    return !backend_refuse;
}

static int guest_map(pool_t *window, int n, const nvn_mapping_t *request) {
    Cpu c = {{(uintptr_t)window, n, (uintptr_t)request}};
    nvnMemoryPoolMapVirtual(&c);
    return (int)c.x[0];
}

enum { VK_IMAGE_TYPE_2D = 1, VK_FORMAT_R8G8B8A8_UNORM = 37, VK_IMAGE_ASPECT_COLOR_BIT = 1,
       VK_IMAGE_USAGE_STORAGE_BIT = 8, VK_TEXTURE_BINDING_SOURCE = 2,
       VK_TEXTURE_BINDING_LEGACY = 4 };

typedef struct TextureFlat3D {
    VkTexImage image;
    struct TextureFlat3D *next;
    uint32_t layer;
} TextureFlat3D;
struct Tex {
    VkTexImage pub;
    tex_t t;
    VkNativePlacement native_placement;
    VmaAllocation alloc, bound_to;
    TextureFlat3D *flat3d;
    int released, retiring, up_retry, superseded, uploaded, material_writable;
    uint64_t content_revision, checked, checked_authority;
    RcRegistryPosition compatibility_position;
    RcRegistryReadObservation source_read_permission;
};
static unsigned submit_epoch;
static struct {
    uint64_t calls, absent, direct_gpu, finalized, ordinary, compatibility, same_operation;
    uint64_t invalid_slot, stale_slot, image_mismatch, not_ready, ordinary_refused, compatibility_refused;
} binding_path;
static RcRegistryPosition vk_exec_resource_position(void) { return (RcRegistryPosition){1, 2}; }
static int from_storage(const Tex *entry) { (void)entry; return 0; }
static int tex_mirrored(const tex_t *t) { (void)t; return 0; }
static int flat3d_current(const Tex *e, const TextureFlat3D *copy, RcRegistryPosition pos, int strict) {
    (void)e; (void)copy; (void)pos; (void)strict; return 0;
}
static int source_binding_ordered(const Tex *e) { (void)e; return 0; }
static int source_binding_current(const Tex *e) { (void)e; return 0; }
static int source_binding_compat_receipt(Tex *e, RcRegistryPosition *position) { (void)e; (void)position; return 0; }
RcRegistry *rc_registry_runtime(void) { return NULL; }
uint64_t rc_registry_authority_epoch(RcRegistry *r) { (void)r; return 0; }

static int native_custody_layout(const Tex *e) {
    const VkTexImage *image = &e->pub;
    return !image->mirrored && nvn_gpu_only(image->addr) &&
        image->format == VK_FORMAT_R8G8B8A8_UNORM && image->type == VK_IMAGE_TYPE_2D &&
        image->aspect == VK_IMAGE_ASPECT_COLOR_BIT && image->scale <= 1 && !image->skip &&
        image->levels == 1 && image->layers == 1 && image->samples == 1;
}
static int native_mapping_layout(const Tex *e) {
    return native_custody_layout(e) && e->t.d.target == NVN_TEXTURE_TARGET_2D &&
           (e->pub.usage & VK_IMAGE_USAGE_STORAGE_BIT);
}
static int native_texture_mapping_matches(const Tex *e, const tex_t *texture) {
    const VkNativeMapping *original = &e->native_placement.original;
    VkNativeMapping selected;
    if (!original->interval.mapping) {
        // A private compatibility image made during a hole cannot serve a newly mapped texture.
        return !e->alloc || e->bound_to || !native_mapping_layout(e) || !vk_native_mapping_capture(texture, &selected);
    }
    if (!vk_native_mapping_capture(texture, &selected)) return 0;
    if (original->interval.range.size == selected.interval.range.size)
        return vk_native_mapping_equal(original, &selected);
    // A compatibility slot can follow a wider or narrower image at the same start. Both full ranges
    // must still be within the same affine mapping. Exact native writer/reader acquisition compares sizes.
    if (selected.interval.range.size < original->interval.range.size) {
        VkNativeMapping current;
        if (!vk_native_mapping_capture(&e->t, &current) || !vk_native_mapping_equal(original, &current)) return 0;
    }
    selected.interval.range.size = original->interval.range.size;
    return vk_native_mapping_equal(original, &selected);
}
int vk_texture_binding_receipt_locked(int id, VkImage expected, RcRegistryPosition *next_write) {
    binding_path.calls++;
    if (next_write) *next_write = (RcRegistryPosition){0};
    if (id < 0 || id >= ntslots || !tslots[id].used) {
        if (expected == VK_NULL_HANDLE) { binding_path.absent++; return 1; }
        binding_path.invalid_slot++; return 0;
    }
    const TexSlot *s = &tslots[id];
    // A retained raw image is insufficient identity: aliases may share it while their current sources differ.
    if (!s->ce || s->cgen != agen[sinfo[id] & 0xffff]) { binding_path.stale_slot++; return 0; }
    Tex *e = s->ce;
    if (!native_texture_mapping_matches(e, &s->t)) { binding_path.stale_slot++; return 0; }
    if (expected && expected != e->pub.image && !e->pub.gone) {
        RcRegistryPosition position = vk_exec_resource_position();
        for (const TextureFlat3D *copy = e->flat3d; copy; copy = copy->next) {
            if (copy->image.image != expected || !flat3d_current(e, copy, position, 0)) continue;
            uint32_t layer = s->chas_view && s->cview.set_layers ? s->cview.min_layer : 0;
            if (copy->layer != layer) continue;
            int ordered = e->pub.gpu_owned || e->content_revision || e->material_writable || !from_storage(e);
            if (ordered && position.ordinal == UINT64_MAX) { binding_path.not_ready++; return 0; }
            RcRegistryPosition edge = {0};
            // The underlying source receipt records this query's single outcome.
            binding_path.calls--;
            int proof = vk_texture_binding_receipt_locked(id, e->pub.image, &edge);
            if (!proof) return 0;
            if (ordered) {
                RcRegistryPosition operation_end = {position.scene, position.ordinal + 1};
                if (!edge.scene || rc_registry_position_compare(operation_end, edge) < 0) edge = operation_end;
            }
            if (next_write) *next_write = edge;
            return VK_TEXTURE_BINDING_SOURCE | (proof & VK_TEXTURE_BINDING_LEGACY);
        }
    }
    if (!expected || e->pub.image != expected || e->pub.gone) { binding_path.image_mismatch++; return 0; }
    if (s->finalized && e->released) { // Exact captured contents do not require a current guest source.
        binding_path.finalized++; return 1;
    }
    if (e->retiring || e->up_retry) { binding_path.not_ready++; return 0; }
    int direct = !from_storage(e) || e->pub.gpu_owned;
    // slot_resolve may retain a released GPU-only slot's own image. The current bucket generation proves this
    // association was selected after release; a CPU slot still requires its finalized exact-content path above.
    if (e->released && (tex_mirrored(&s->t) || e->superseded || !direct)) {
        binding_path.not_ready++; return 0;
    }
    // Direct/bound and GPU-authored images have no guest-to-image upload to certify. Their contents follow the
    // existing GPU command/barrier path; requiring a CPU-source receipt here would retry a nonexistent operation.
    if (direct) { binding_path.direct_gpu++; return 1; }
    if (!e->uploaded) { binding_path.not_ready++; return 0; }
    if (source_binding_ordered(e)) {
        if (!source_binding_current(e)) { binding_path.ordinary_refused++; return 0; }
        RcRegistryPosition edge = e->source_read_permission.next_write;
        // Ordinary sampled inputs exclude their command's writable aliases. Stop an aggregate at the producer's
        // read phase, before its write phase; otherwise reuse would skip source_binding_current's alias guard.
        if (rc_registry_position_valid(edge)) {
            if (edge.ordinal <= 1) { binding_path.ordinary_refused++; return 0; }
            edge.ordinal--;
        }
        RcRegistryPosition sealed = rc_registry_sealed_deadline(e->source_read_permission.sealed_through);
        if (!rc_registry_position_valid(sealed)) { binding_path.ordinary_refused++; return 0; }
        if (!rc_registry_position_valid(edge) || rc_registry_position_compare(sealed, edge) < 0) edge = sealed;
        if (next_write) *next_write = edge;
        binding_path.ordinary++;
        return VK_TEXTURE_BINDING_SOURCE;
    }
    if (source_binding_compat_receipt(e, next_write)) { binding_path.compatibility++; return VK_TEXTURE_BINDING_SOURCE; }
    // Failed/unsupported interval preparation retains only its exact operation, never an unchecked epoch-wide hit.
    RcRegistryPosition now = vk_exec_resource_position();
    uint64_t authority = rc_registry_authority_epoch(rc_registry_runtime());
    if (e->checked != submit_epoch || !authority || e->checked_authority != authority ||
        !rc_registry_position_valid(now) || rc_registry_position_compare(now, e->compatibility_position)) {
        binding_path.compatibility_refused++; return 0;
    }
    if (next_write && rc_registry_position_valid(now))
        *next_write = (RcRegistryPosition){now.scene, now.ordinal + 1};
    binding_path.same_operation++;
    return VK_TEXTURE_BINDING_SOURCE | VK_TEXTURE_BINDING_LEGACY;
}

static void test_retirement(void) {
    VkImage image = 7;
    VkImageView written = 8, sampled = 9;
    RcRegistryPosition cleared_at = {99, 2}, issued_at = {10, 4};
    VkNativeImageFact fact;
    uint64_t registration, serial, batch, same_batch;
    VkCtx ctx = {.device = 1, .timeline = 1, .vma = 1};
    current_fence = 10;
    vk_native_image_begin(image);
    vk_native_image_init(image, VK_NATIVE_INIT_ZERO_CLEAR, cleared_at, 0, 3);
    VkNativeImageHold *hold = vk_texture_native_use_locked(0, image, &registration, &serial, &batch, NULL);
    assert(hold && vk_native_image_busy(image) && registration == 13 && serial == 11 && batch == 1);
    assert(vk_texture_native_use_locked(0, image, &registration, &serial, &same_batch, NULL) == hold);
    assert(same_batch == batch && texture_uses.native_nodes == 1 && hold->uses == 1);
    assert(!vk_texture_native_use_locked(0, 999, &registration, &serial, &same_batch, NULL));
    VkNativeImageIssue issue = {.position = issued_at, .fence = current_fence, .batch = batch,
                                .program = 99, .view = written, .binding = 3};
    assert(vk_native_image_fact(hold, &fact, &issue));
    uint64_t first_generation = fact.generation;
    assert(first_generation && fact.init == VK_NATIVE_INIT_ZERO_CLEAR && fact.init_upload == 3);
    vk_native_image_effect(image, issued_at);
    assert(vk_native_image_fact(hold, &fact, NULL));
    assert(fact.producer.view == written && rc_registry_position_compare(fact.last_effect, issued_at) == 0);

    vk_defer_image_owned_view(image, written);
    vk_defer_image_owned_view(image, sampled);
    assert(!compat_views);
    dead = malloc(sizeof *dead);
    assert(dead);
    ndead = 1;
    dead[0] = (Dead){.kind = DEAD_IMAGE, .handle = image, .seq = 3, .tl = current_fence,
                     .native = native_image_detach(image)};
    assert(dead[0].native == hold && !vk_native_image_acquire(image));
    reached = 10;
    done_seq = 3;
    collect_locked_out(&ctx, NULL, NULL, NULL);
    assert(ndead == 1 && !destroyed_count);
    TextureUseBatch *sealed = vk_texture_uses_seal(10, 3);
    vk_texture_uses_complete(10, 3);
    collect_locked_out(&ctx, NULL, NULL, NULL);
    assert(ndead == 1 && !destroyed_count);
    vk_texture_uses_handed(sealed);
    vk_texture_uses_complete(10, 3);
    assert(!texture_uses.batches && !texture_uses.native_nodes);
    collect_locked_out(&ctx, NULL, NULL, NULL);
    assert(!ndead && destroyed_count == 3 && destroyed_handles[0] == sampled &&
        destroyed_handles[1] == written && destroyed_handles[2] == image);

    vk_native_image_begin(image);
    current_fence = 11;
    hold = vk_texture_native_use_locked(0, image, &registration, &serial, &batch, NULL);
    assert(hold && vk_native_image_fact(hold, &fact, NULL) && fact.generation != first_generation && !fact.producer.batch);
    vk_native_image_init(image, VK_NATIVE_INIT_BUFFER_COPY, (RcRegistryPosition){11, 2}, 11, 0);
    issue = (VkNativeImageIssue){.position = {11, 4}, .fence = 11, .batch = batch, .view = written};
    assert(vk_native_image_fact(hold, &fact, &issue) && fact.init == VK_NATIVE_INIT_BUFFER_COPY);
    TextureUseBatch *abandoned = vk_texture_uses_seal(11, 3);
    vk_texture_uses_abandon(abandoned);
    vk_texture_uses_cancel_unsubmitted(10);
    assert(!texture_uses.batches && !texture_uses.native_nodes && !vk_native_image_busy(image));
    hold = vk_texture_native_use_locked(0, image, &registration, &serial, &same_batch, NULL);
    assert(hold && same_batch != batch && vk_native_image_fact(hold, &fact, NULL) && fact.producer.batch == batch);
    vk_texture_uses_cancel(11);
    assert(!vk_native_image_busy(image) && !texture_uses.native_nodes);
    vk_defer_image_owned_view(image, sampled);
    assert(compat_views == 1);
    free(native_image_detach(image));
    free(dead);
    puts("Native image and exact views survive recording and hand-over, and abandoned uses release correctly.");
}

static void test_virtual_placement(void) {
    const uint64_t base = UINT64_C(0x8000000000), span = 410u << 20;
    const uint64_t offset = 0x3f48e00, size = 0xb64000;
    pool_t virtual_key = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1, .mem = (void *)(uintptr_t)base, .size = span};
    pool_t physical_key[2] = {
        {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .size = span},
        {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .size = span},
    };
    PoolRec window = {.key = &virtual_key, .kind = POOL_VIRT, .flags = 0x2a1, .lo = base, .size = span};
    PoolRec physical[2] = {
        {.key = &physical_key[0], .kind = POOL_PHYS, .flags = 0x18c, .size = span,
         .alloc = (void *)1, .placement_memory = 3, .placement_size = span},
        {.key = &physical_key[1], .kind = POOL_PHYS, .flags = 0x18c, .size = span,
         .alloc = (void *)2, .placement_memory = 4, .placement_size = span},
    };
    window.npages = span / NVN_VPOOL_PAGE;
    window.pt = calloc(window.npages, sizeof *window.pt);
    assert(window.pt);
    phys_list[0] = &physical[0];
    phys_list[1] = &physical[1];
    nphys = 2;
    next_object_serial = 100;
    assert(placement_pool_open(&window) && placement_pool_open(&physical[0]) && placement_pool_open(&physical[1]));
    const pidx_ent entry = {.lo = base, .hi = base + span, .key = &virtual_key, .buf = &window};
    assert(pidx_insert(&pool_index, &entry));
    nvn_mapping_t first = {.physical_pool = (const NVNmemoryPool *)&physical_key[0], .size = span};
    assert(guest_map(&virtual_key, 1, &first));
    tex_t texture = {.pool = &virtual_key, .pool_flags = 0x2a1, .off = offset,
                     .mem = (uint8_t *)(uintptr_t)(base + offset), .serial = 102,
                     .d = {.target = NVN_TEXTURE_TARGET_2D, .width = 2580, .height = 1080}, .L.size = size};
    VkNativeMapping original, selected;
    assert(vk_native_mapping_capture(&texture, &original));
    assert(original.interval.range.offset == offset && original.interval.range.size == size &&
           original.interval.address == base + offset && original.virtual_flags == 0x2a1 &&
           original.physical_flags == 0x18c && original.texture_serial_cut == 100);
    tex_t bad = texture;
    ++bad.off;
    assert(!vk_native_mapping_capture(&bad, &selected));
    bad = texture;
    bad.pool = &physical_key[0];
    assert(!vk_native_mapping_capture(&bad, &selected));
    bad = texture;
    bad.pool_flags = 0x2a0;
    assert(!vk_native_mapping_capture(&bad, &selected));
    bad = texture;
    bad.serial = 100;
    assert(!vk_native_mapping_capture(&bad, &selected));
    nvn_mapping_t invalid[2] = {first, first};
    invalid[1].virtual_offset = span;
    assert(!guest_map(&virtual_key, 2, invalid));
    assert(vk_native_mapping_capture(&texture, &selected) && vk_native_mapping_equal(&original, &selected));

    const VmaAllocationInfo allocation = {.deviceMemory = 5, .offset = 0x40000, .size = 0xc00000};
    const VkMemoryRequirements requirement = {.size = 0xbc0000, .alignment = 0x10000};
    assert(native_placement_independent(&original, &allocation, &requirement));
    VmaAllocationInfo overlapping = allocation;
    overlapping.deviceMemory = original.pool_memory;
    assert(!native_placement_independent(&original, &overlapping, &requirement));
    overlapping.offset = span;
    assert(native_placement_independent(&original, &overlapping, &requirement));
    ++overlapping.offset;
    assert(!native_placement_independent(&original, &overlapping, &requirement));

    const VkNativePlacement placement = {.original = original, .memory = allocation.deviceMemory,
        .offset = allocation.offset, .size = requirement.size, .alignment = requirement.alignment};
    const VkImage image = 20, successor = 21;
    const VkTexImage image_layout = {.image = image, .addr = base + offset, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .type = VK_IMAGE_TYPE_2D, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .usage = VK_IMAGE_USAGE_STORAGE_BIT,
        .width = 2580, .height = 1080, .levels = 1, .layers = 1, .samples = 1};
    Tex cached = {.pub = image_layout, .t = texture, .alloc = (void *)3, .native_placement = placement};
    vk_native_image_place(image, &placement);
    current_fence = 12;
    tslots[0].t = texture;
    tslots[0].ce = &cached;
    assert(vk_texture_binding_receipt_locked(0, image, NULL));
    uint64_t registration, serial, batch;
    VkNativeImageHold *older = vk_texture_native_use_locked(0, image, &registration, &serial, &batch, NULL);
    assert(older && serial == texture.serial && batch);
    vk_texture_native_clear(&texture, image, 12, (RcRegistryPosition){12, 2});
    const VkNativeImageIssue writer = {.position = {12, 6}, .fence = 12, .batch = batch, .view = 22};
    VkNativeImageFact fact;
    assert(vk_native_image_fact(older, &fact, &writer) && fact.producer_clear.position.ordinal == 2);
    vk_native_image_effect(image, writer.position);
    assert(vk_native_image_fact(older, &fact, NULL) && fact.producer_clear.batch == batch);
    VPage alias_page = {.phys = &physical[0], .off = offset & ~(NVN_VPOOL_PAGE - 1)};
    const uint64_t alias_address = base + span + NVN_VPOOL_PAGE;
    PoolRec alias = {.kind = POOL_VIRT, .lo = alias_address, .size = NVN_VPOOL_PAGE, .flags = 0x221,
        .pt = &alias_page, .npages = 1};
    const pidx_ent alias_entry = {.lo = alias.lo, .hi = alias.lo + alias.size, .key = &alias, .buf = &alias};
    assert(pidx_insert(&pool_index, &alias_entry));
    VkNativeEffectSet empty = {.topology = vk_native_effect_topology()};
    VkNativeEffectSet author = empty, foreign = empty, other = empty, duplicate = empty;
    vk_native_effect_note(&author, base + offset, size, image, 2);
    vk_native_effect_note(&foreign, alias_address + offset % NVN_VPOOL_PAGE + 4, 4, 0, 0);
    alias_page.phys = &physical[1];
    vk_native_effect_note(&other, alias_address + offset % NVN_VPOOL_PAGE + 4, 4, 0, 0);
    alias_page.phys = &physical[0];
    vk_native_effect_note(&duplicate, base + offset, size, image, 3);
    assert(author.count == 1 && rc_range_equal(author.extents[0].range, original.interval.range));
    assert(foreign.count == 1 && foreign.extents[0].range.offset == offset + 4 &&
           foreign.extents[0].range.backing == original.interval.range.backing);
    assert(other.count == 1 && other.extents[0].range.backing != original.interval.range.backing);
    vk_native_effect_begin(12);
    const RcRegistryPosition before = {12, 1}, rejected = {12, 5}, written = {12, 7}, read_after = {12, 11}, future = {12, 13};
    const RcRegistryPosition initialized = {12, 3};
    vk_native_effect_publish(before, &foreign);
    vk_native_effect_publish(rejected, &other);
    vk_native_effect_publish(written, &author);
    vk_native_effect_publish((RcRegistryPosition){12, 9}, &empty);
    vk_native_effect_publish(read_after, &empty);
    vk_native_effect_publish(future, &foreign);
    assert(vk_native_effect_check(original.interval.range, initialized, written, written, image, 2) == VK_NATIVE_EFFECT_READY);
    assert(vk_native_image_publish_content(older, &writer, &image_layout, texture.serial, 2));
    assert(vk_texture_native_content_active_locked(12));
    view_t selected_view;
    int has_view;
    VkNativeEffectResult status;
    VkNativeImageFact authority;
    const RcRegistryPosition reader = {12, 10};
    assert(vk_texture_native_content_select_locked(0, reader, 12, &authority, &selected_view, &has_view, &status));
    assert(authority.content_image.image == image && authority.producer_clear.position.ordinal == 2);

    vk_native_effect_publish(rejected, &foreign);
    assert(!vk_texture_native_content_select_locked(0, reader, 12, &authority, &selected_view, &has_view, &status));
    assert(status == VK_NATIVE_EFFECT_CONFLICT);
    vk_native_effect_publish(rejected, &empty);
    vk_native_effect_publish((RcRegistryPosition){12, 9}, &foreign);
    assert(!vk_texture_native_content_select_locked(0, reader, 12, &authority, &selected_view, &has_view, &status));
    assert(status == VK_NATIVE_EFFECT_CONFLICT);
    vk_native_effect_publish((RcRegistryPosition){12, 9}, &empty);
    vk_native_effect_publish(written, &duplicate);
    assert(vk_native_effect_check(original.interval.range, initialized, written, written, image, 2) == VK_NATIVE_EFFECT_CONFLICT);
    vk_native_effect_publish(written, &author);
    vk_native_effect_unordered(reader);
    assert(!vk_texture_native_content_select_locked(0, reader, 12, &authority, &selected_view, &has_view, &status));
    assert(status == VK_NATIVE_EFFECT_UNKNOWN);
    vk_native_effect_publish(read_after, &empty);
    sealed_through = 9;
    assert(vk_native_effect_check(original.interval.range, initialized, read_after, written, image, 2) == VK_NATIVE_EFFECT_UNSEALED);
    sealed_through = UINT64_MAX;
    vk_native_effect_begin(12);
    assert(vk_native_effect_check(original.interval.range, initialized, read_after, written, image, 2) == VK_NATIVE_EFFECT_UNSEALED);
    assert(pidx_remove(&pool_index, &alias, NULL));

    // Changing an unrelated page leaves the exact selected interval current.
    const nvn_mapping_t unrelated = {.physical_pool = (const NVNmemoryPool *)&physical_key[1], .size = NVN_VPOOL_PAGE};
    assert(guest_map(&virtual_key, 1, &unrelated));
    assert(vk_native_mapping_capture(&texture, &selected) && vk_native_mapping_equal(&original, &selected));
    assert(vk_texture_binding_receipt_locked(0, image, NULL));
    // Identical guest and backing offsets still publish a new mapping incarnation.
    assert(guest_map(&virtual_key, 1, &first));
    assert(vk_native_mapping_capture(&texture, &selected) && !vk_native_mapping_equal(&original, &selected));
    assert(selected.interval.range.backing == original.interval.range.backing);
    assert(!vk_texture_binding_receipt_locked(0, image, NULL));
    VkNativeMappingQualification refused = {0};
    assert(!vk_texture_native_use_locked(0, image, &registration, &serial, &batch, &refused));
    assert(refused.result == VK_NATIVE_MAP_CHANGED && refused.owner && refused.pool == &virtual_key && refused.flags == 0x2a1);
    assert(vk_native_image_fact(older, &fact, NULL) && vk_native_mapping_equal(&original, &fact.placement.original));
    assert(fact.producer.view == 22 && fact.producer_clear.position.ordinal == 2);

    nvn_mapping_t replace = {.physical_pool = (const NVNmemoryPool *)&physical_key[1], .size = span};
    assert(guest_map(&virtual_key, 1, &replace));
    assert(vk_native_mapping_capture(&texture, &selected) && selected.interval.range.backing != original.interval.range.backing);
    assert(!vk_texture_binding_receipt_locked(0, image, NULL));
    VkNativePlacement second = placement;
    second.original = selected;
    vk_native_image_place(successor, &second);
    cached.native_placement = second;
    cached.pub.image = successor;
    assert(vk_texture_binding_receipt_locked(0, successor, NULL));
    VkNativeImageHold *new_owner = vk_texture_native_use_locked(0, successor, &registration, &serial, &batch, NULL);
    assert(new_owner && new_owner != older && older->uses && new_owner->uses);
    assert(vk_native_image_fact(new_owner, &fact, NULL) && !fact.producer.batch && !fact.guest_clear.batch);
    vk_texture_native_clear(&texture, successor, 12, (RcRegistryPosition){12, 8});
    vk_native_image_effect(successor, (RcRegistryPosition){12, 10});
    VkNativeImageIssue later = {.position = {12, 12}, .fence = 12, .batch = batch, .view = 23};
    assert(vk_native_image_fact(new_owner, &fact, &later) && !fact.producer_clear.batch);
    vk_texture_uses_cancel(12);
    assert(!vk_native_image_busy(image) && !vk_native_image_busy(successor));
    assert(!vk_texture_native_content_active_locked(12));
    assert(!vk_texture_native_content_select_locked(0, reader, 12, &authority, &selected_view, &has_view, &status));
    new_owner = vk_texture_native_use_locked(0, successor, &registration, &serial, &batch, NULL);
    assert(new_owner && batch != later.batch);
    later.batch = batch;
    assert(vk_native_image_fact(new_owner, &fact, &later) && !fact.producer_clear.batch);
    vk_texture_uses_cancel(12);

    const nvn_mapping_t unmap = {.size = span};
    assert(guest_map(&virtual_key, 1, &unmap));
    assert(!vk_texture_binding_receipt_locked(0, successor, NULL));
    cached.native_placement = (VkNativePlacement){0};
    assert(vk_texture_binding_receipt_locked(0, successor, NULL)); // compatibility image created in the hole
    assert(guest_map(&virtual_key, 1, &replace));
    assert(!vk_texture_binding_receipt_locked(0, successor, NULL));
    tslots[0].ce = NULL;

    // Pool object address reuse is independent of virtual interval remapping.
    placement_pool_close(&window);
    next_object_serial = 200;
    assert(placement_pool_open(&window) && guest_map(&virtual_key, 1, &replace));
    assert(!vk_native_mapping_capture(&texture, &selected));
    texture.serial = 201;
    assert(vk_native_mapping_capture(&texture, &selected) && selected.window != original.window);
    const uint64_t split = 0x4000000;
    nvn_mapping_t pieces[2] = {replace, replace};
    pieces[0].size = split;
    pieces[1].virtual_offset = pieces[1].physical_offset = split;
    pieces[1].size = span - split;
    assert(guest_map(&virtual_key, 2, pieces));
    assert(vk_native_mapping_probe(&texture, &selected) == VK_NATIVE_MAP_SPAN);
    assert(guest_map(&virtual_key, 1, &replace) && vk_native_mapping_capture(&texture, &selected));
    nvn_mapping_t hole = {.virtual_offset = offset & ~(NVN_VPOOL_PAGE - 1), .size = NVN_VPOOL_PAGE};
    assert(guest_map(&virtual_key, 1, &hole));
    assert(vk_native_mapping_probe(&texture, &selected) == VK_NATIVE_MAP_HOLE);
    placement_pool_close(&physical[1]);
    placement_pool_close(&physical[0]);
    placement_pool_close(&window);
    assert(rc_backing_store_destroy(placement_topology) == RC_BACKING_OK);
    free(window.pt);
    free(pool_index.e);
    free(pool_index.maxhi);
    pool_index = (pidx){0};
    placement_topology = NULL;
    free(native_image_detach(image));
    free(native_image_detach(successor));
    puts("Exact virtual placement rejects invalid ranges, protection/handle mismatch, remap ABA and crossed clear boundaries.");
    puts("Native plane admission follows a sealed canonical clear and writer, selects the held owner, and rejects actual alias, open-prefix and unknown-output cuts.");
}

static void test_guest_transactions(void) {
    const uint64_t base = UINT64_C(0x8000000000), size = 4 * NVN_VPOOL_PAGE;
    pool_t virtual_key = {.magic = NVN_POOL_MAGIC, .mem = (void *)(uintptr_t)base, .size = size, .flags = 0x2a1};
    pool_t keys[2] = {{.magic = NVN_POOL_MAGIC, .size = size, .flags = 0x18c},
                     {.magic = NVN_POOL_MAGIC, .size = size, .flags = 0x18c}};
    PoolRec physical[2] = {{.key = &keys[0], .kind = POOL_PHYS, .flags = 0x18c, .size = size, .alloc = (void *)1},
                           {.key = &keys[1], .kind = POOL_PHYS, .flags = 0x18c, .size = size, .alloc = (void *)2}};
    VPage pages[4] = {0};
    PoolRec window = {.key = &virtual_key, .kind = POOL_VIRT, .lo = base, .size = size, .flags = 0x2a1, .pt = pages};
    placement_topology = rc_backing_store_create((RcBackingConfig){2, 1, 3, 1, 1});
    assert(placement_topology && placement_pool_open(&window));
    for (int i = 0; i < 2; ++i) {
        assert(placement_pool_open(&physical[i]));
        phys_list[i] = &physical[i];
    }
    const pidx_ent entry = {.lo = base, .hi = base + size, .key = &virtual_key, .buf = &window};
    assert(pidx_insert(&pool_index, &entry));
    const nvn_mapping_t original = {.physical_pool = (const NVNmemoryPool *)&keys[0], .size = size};
    assert(guest_map(&virtual_key, 1, &original));
    const tex_t texture = {.pool = &virtual_key, .mem = virtual_key.mem, .pool_flags = 0x2a1, .L.size = size,
                           .serial = next_object_serial + 1};
    VkNativeMapping before, after;
    assert(vk_native_mapping_capture(&texture, &before));
    uint64_t generation = pool_gen, gpa = gpa_publications;
    unsigned motion = forgot_motion;
    nvn_mapping_t requests[3] = {original, original, original};
    requests[0].physical_pool = (const NVNmemoryPool *)&keys[1];
    requests[1].size = requests[2].size = NVN_VPOOL_PAGE;
    requests[1].virtual_offset = requests[1].physical_offset = NVN_VPOOL_PAGE;
    requests[2].virtual_offset = requests[2].physical_offset = 3 * NVN_VPOOL_PAGE;
    assert(!guest_map(&virtual_key, 3, requests)); // four resulting intervals exceed this test store
    assert(pool_gen == generation && forgot_motion == motion && gpa_publications == gpa);
    assert(vk_native_mapping_capture(&texture, &after) && vk_native_mapping_equal(&before, &after));
    for (uint64_t i = 0; i < 4; ++i) assert(pages[i].phys == &physical[0] && pages[i].off == i * NVN_VPOOL_PAGE);
    assert(guest_map(&virtual_key, 2, requests)); // second request wins precisely on its overlap
    assert(pages[0].phys == &physical[1] && pages[1].phys == &physical[0] && pages[2].phys == &physical[1]);
    assert(vk_native_mapping_probe(&texture, &after) == VK_NATIVE_MAP_SPAN);
    requests[1] = original;
    assert(guest_map(&virtual_key, 2, requests)); // same interval appears twice, last publisher wins
    assert(vk_native_mapping_capture(&texture, &after) && after.interval.range.backing == before.interval.range.backing &&
           !vk_native_mapping_equal(&before, &after));
    placement_pool_close(&window);
    for (int i = 0; i < 2; ++i) placement_pool_close(&physical[i]);
    assert(rc_backing_store_destroy(placement_topology) == RC_BACKING_OK);
    placement_topology = NULL;
    free(pool_index.e);
    free(pool_index.maxhi);
}

static void test_live_guest_pool_replacement(void) {
    const uint64_t base = UINT64_C(0x8000000000), size = NVN_VPOOL_PAGE;
    pool_t live = {.magic = NVN_POOL_MAGIC, .mem = (void *)(uintptr_t)base, .size = size, .flags = 0x2a1, .span = size};
    pool_publish(&live, &live);
    const pool_builder_t builder = {.size = size * 2, .flags = 0x2a1};
    const unsigned motion = forgot_motion;
    next_guest_window = base + size;
    backend_refuse = 1;
    Cpu c = {{(uintptr_t)&live, (uintptr_t)&builder}};
    nvnMemoryPoolInitialize(&c);
    assert(!c.x[0] && (uintptr_t)live.mem == base && live.size == size && live.magic == NVN_POOL_MAGIC);
    assert((uintptr_t)backend_old == base && (uintptr_t)backend_staged == next_guest_window);
    assert(released_window == next_guest_window && forgot_motion == motion && pidx_find(&guest_pool_index, base, 1));
    assert(nvn_pool_setup_for(&live) == &live);
    backend_refuse = 0;
    c = (Cpu){{(uintptr_t)&live, (uintptr_t)&builder}};
    nvnMemoryPoolInitialize(&c);
    assert(c.x[0] == 1 && live.size == size * 2 && (uintptr_t)live.mem == next_guest_window);
    assert(released_window == base && forgot_motion == motion + 1 && !pidx_find(&guest_pool_index, base, 1));
    assert(pidx_find(&guest_pool_index, next_guest_window, 1)->key == &live);
    free(guest_pool_index.e);
    free(guest_pool_index.maxhi);
    puts("Guest pool calls preserve the live object and native page mapping on refusal, and publish overlap or duplicate requests in order.");
}

int main(void) {
    test_retirement();
    test_virtual_placement();
    test_guest_transactions();
    test_live_guest_pool_replacement();
}
