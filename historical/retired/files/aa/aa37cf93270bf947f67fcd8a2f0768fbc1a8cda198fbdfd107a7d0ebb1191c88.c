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

/* collector */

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

/* batch */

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
