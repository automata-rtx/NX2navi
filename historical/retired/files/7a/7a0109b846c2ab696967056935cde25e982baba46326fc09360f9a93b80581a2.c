#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uintptr_t VkImage, VkImageView, VkBuffer;
typedef void *VmaAllocation;
typedef int PlatRMutex, PlatOnce;
enum { REC_VIEW, REC_IMAGE, REC_BUFFER, PLAT_ONCE_INIT, NVN_TEXTURE_TARGET_2D };

#include "vk_native_custody.h"

static PlatRMutex cmd_lock;
static PlatOnce cmd_once = PLAT_ONCE_INIT;
static void cmd_init(void *ignored) { (void)ignored; }
static void plat_once(PlatOnce *once, void (*fn)(void *), void *ctx) {
    if (!*once) { *once = 1; fn(ctx); }
}
static void plat_rmutex_lock(PlatRMutex *mutex) { ++*mutex; }
static void plat_rmutex_unlock(PlatRMutex *mutex) { assert(*mutex); --*mutex; }
static void rt_fatal(const char *what) { fputs(what, stderr); abort(); }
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
typedef struct { int used; struct { uintptr_t mem; uint64_t serial; struct { int target; } d; } t; } TexSlot;
static TexSlot tslots[1] = {{.used = 1, .t = {.mem = 0x8000, .serial = 11, .d.target = NVN_TEXTURE_TARGET_2D}}};
static int ntslots = 1;
static uint64_t sinfo[] = {13u << 16};
static int nvn_gpu_only(uintptr_t ptr) { return ptr >= 0x8000; }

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
VkNativeImageHold *vk_texture_native_use_locked(int id, VkImage image, uint64_t *registration,
                                                uint64_t *serial, uint64_t *batch_id) {
    if (id < 0 || id >= ntslots || !tslots[id].used || !vk_exec_recording_fence()) return NULL;
    const TexSlot *slot = &tslots[id];
    if (slot->t.d.target != NVN_TEXTURE_TARGET_2D || !nvn_gpu_only((uintptr_t)slot->t.mem)) return NULL;
    VkNativeImageHold *hold = vk_native_image_acquire(image);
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
    *registration = sinfo[id] >> 16;
    *serial = slot->t.serial;
    *batch_id = batch->id;
    return hold;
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

int main(void) {
    VkImage image = 7;
    VkImageView written = 8, sampled = 9;
    RcRegistryPosition cleared_at = {99, 2}, issued_at = {10, 4};
    VkNativeImageFact fact;
    uint64_t registration, serial, batch, same_batch;
    VkCtx ctx = {.device = 1, .timeline = 1, .vma = 1};
    current_fence = 10;
    vk_native_image_begin(image);
    vk_native_image_init(image, VK_NATIVE_INIT_ZERO_CLEAR, cleared_at, 0, 3);
    VkNativeImageHold *hold = vk_texture_native_use_locked(0, image, &registration, &serial, &batch);
    assert(hold && vk_native_image_busy(image) && registration == 13 && serial == 11 && batch == 1);
    assert(vk_texture_native_use_locked(0, image, &registration, &serial, &same_batch) == hold);
    assert(same_batch == batch && texture_uses.native_nodes == 1 && hold->uses == 1);
    assert(!vk_texture_native_use_locked(0, 999, &registration, &serial, &same_batch));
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
    hold = vk_texture_native_use_locked(0, image, &registration, &serial, &batch);
    assert(hold && vk_native_image_fact(hold, &fact, NULL) && fact.generation != first_generation && !fact.producer.batch);
    vk_native_image_init(image, VK_NATIVE_INIT_BUFFER_COPY, (RcRegistryPosition){11, 2}, 11, 0);
    issue = (VkNativeImageIssue){.position = {11, 4}, .fence = 11, .batch = batch, .view = written};
    assert(vk_native_image_fact(hold, &fact, &issue) && fact.init == VK_NATIVE_INIT_BUFFER_COPY);
    TextureUseBatch *abandoned = vk_texture_uses_seal(11, 3);
    vk_texture_uses_abandon(abandoned);
    vk_texture_uses_cancel_unsubmitted(10);
    assert(!texture_uses.batches && !texture_uses.native_nodes && !vk_native_image_busy(image));
    hold = vk_texture_native_use_locked(0, image, &registration, &serial, &same_batch);
    assert(hold && same_batch != batch && vk_native_image_fact(hold, &fact, NULL) && fact.producer.batch == batch);
    vk_texture_uses_cancel(11);
    assert(!vk_native_image_busy(image) && !texture_uses.native_nodes);
    vk_defer_image_owned_view(image, sampled);
    assert(compat_views == 1);
    free(native_image_detach(image));
    free(dead);
    puts("Native image and exact views survive recording and hand-over, and abandoned uses release correctly.");
}
