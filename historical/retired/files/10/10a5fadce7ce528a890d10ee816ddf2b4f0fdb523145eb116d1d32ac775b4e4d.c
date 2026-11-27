#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
enum { TEXTURE_BATCH_SEALED = 1, TEXTURE_BATCH_HANDED, TEXTURE_BATCH_ABANDONED };
typedef struct { unsigned users; uint64_t generation; } VkSamplerSetLease;
typedef struct TextureSamplerUse {
    VkSamplerSetLease *lease;
    const void *sealed_images;
    struct TextureSamplerUse *next;
} TextureSamplerUse;
typedef struct TextureUseBatch {
    uint64_t id, fence, queue_point;
    unsigned handover;
    TextureSamplerUse *samplers;
    struct TextureUseBatch *next;
} TextureUseBatch;
static struct { TextureUseBatch *sealed_head; } texture_uses;
static int locks;
static void lock(void) { assert(!locks++); }
static void unlock(void) { assert(locks-- == 1); }
static int vk_sampler_publication_trace(void) { return 0; }
static void rt_log(const char *fmt, ...) { (void)fmt; }
static void texture_sampler_uses_release(TextureUseBatch *batch) {
    for (TextureSamplerUse *use = batch->samplers; use;) {
        TextureSamplerUse *next = use->next;
        if (vk_sampler_publication_trace()) {
            static uint32_t traced;
            if (traced++ < 256) {
                uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
                rt_log("resource-core sampler-pool retire set_gen=%llu scene=%llu part=%llu disposition=%s",
                    (unsigned long long)use->lease->generation, (unsigned long long)batch->fence,
                    (unsigned long long)batch->id, state == TEXTURE_BATCH_HANDED ? "completed" : "canceled");
            }
        }
        __atomic_sub_fetch(&use->lease->users, 1, __ATOMIC_ACQ_REL);
        free(use);
        use = next;
    }
    batch->samplers = NULL;
}

void vk_texture_sampler_prefix_complete(uint64_t queue_point) {
    if (!queue_point) return;
    lock();
    for (TextureUseBatch *batch = texture_uses.sealed_head; batch; batch = batch->next) {
        if (__atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE) == TEXTURE_BATCH_HANDED &&
                batch->queue_point && batch->queue_point <= queue_point)
            texture_sampler_uses_release(batch);
    }
    unlock();
}


int main(void) {
    VkSamplerSetLease first = {.users = 2}, later = {.users = 1}, unhanded = {.users = 2}, unknown = {.users = 1};
    TextureUseBatch batches[] = {
        {.queue_point = 1, .handover = TEXTURE_BATCH_SEALED},
        {.queue_point = 2, .handover = TEXTURE_BATCH_HANDED},
        {.queue_point = 3, .handover = TEXTURE_BATCH_ABANDONED},
        {.queue_point = 4, .handover = TEXTURE_BATCH_HANDED},
        {.queue_point = 6, .handover = TEXTURE_BATCH_HANDED},
        {.queue_point = 0, .handover = TEXTURE_BATCH_HANDED},
    };
    VkSamplerSetLease *leases[] = {&unhanded, &first, &unhanded, &first, &later, &unknown};
    for (size_t i = 0; i < 6; ++i) {
        TextureSamplerUse *use = calloc(1, sizeof *use);
        assert(use);
        use->lease = leases[i];
        batches[i].samplers = use;
        batches[i].next = i == 5 ? NULL : &batches[i + 1];
    }
    texture_uses.sealed_head = batches;
    vk_texture_sampler_prefix_complete(0);
    assert(first.users == 2 && later.users == 1 && unhanded.users == 2 && unknown.users == 1);
    vk_texture_sampler_prefix_complete(2);
    assert(first.users == 1 && later.users == 1 && unhanded.users == 2 && unknown.users == 1);
    vk_texture_sampler_prefix_complete(2);
    assert(first.users == 1);
    vk_texture_sampler_prefix_complete(5);
    assert(!first.users && later.users == 1 && unhanded.users == 2 && unknown.users == 1);
    vk_texture_sampler_prefix_complete(6);
    assert(!later.users && unhanded.users == 2 && unknown.users == 1);
    for (size_t i = 0; i < 6; ++i) texture_sampler_uses_release(&batches[i]);
    assert(!unhanded.users && !unknown.users && !locks);
}
