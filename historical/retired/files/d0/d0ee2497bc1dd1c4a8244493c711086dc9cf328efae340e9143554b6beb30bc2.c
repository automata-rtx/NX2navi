#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define POOL_SETS 32
#define POOL_NAMED_SPARES 4
#define POOL_NAMED_IDLE_FRAMES 120
#define VK_SUCCESS 0
#define VK_ERROR_DEVICE_LOST (-4)
#define VK_NULL_HANDLE 0

typedef int VkResult, VkDescriptorPool, VkDescriptorSet;
static struct {
    VkDescriptorSet sets[POOL_SETS];
    VkDescriptorPool overflow[POOL_SETS];
    uint64_t named_spare_until[POOL_SETS], set_fence[POOL_SETS], set_synced[POOL_SETS];
    void *publication[POOL_SETS];
    unsigned set_rebuild[POOL_SETS];
    int layout, marks, nsets, regular_sets;
    unsigned descriptor_limit, named_spares;
    uint64_t frame, named_spare_admits, named_spare_denied, named_spare_retry_frame;
} PL;
static struct { struct { unsigned users; } lease; } sampler_sets[POOL_SETS];
static struct { uint64_t frames; } gfx_counters;
static struct { int device; } mock_context;
static unsigned attempts, drops;
static int refused;

static typeof(mock_context) *vk_ctx(void) { return &mock_context; }
static int rt_knob(const char *key, const char *fallback) { (void)key; return *fallback == '1'; }
static void rt_fatal(const char *format, ...) { fputs(format, stderr); abort(); }
static VkResult pool_alloc_sets(int layout, int count, int marks, VkDescriptorPool *pool, VkDescriptorSet *set) {
    assert(count == 1);
    (void)layout;
    (void)marks;
    ++attempts;
    if (refused) return -3;
    *set = *pool = (int)attempts + 10;
    return VK_SUCCESS;
}
static void pool_mark_set(VkDescriptorSet set) { assert(set); }
static void named_marks_destroy(int index, int idle) { assert(!idle && !sampler_sets[index].lease.users); }
static void vk_texture_publication_release(void *publication) { (void)publication; }
static void vkDestroyDescriptorPool(int device, VkDescriptorPool pool, void *allocator) {
    (void)device;
    assert(pool && !allocator);
    drops++;
}
static void sampler_publication_reset(int index) { assert(!sampler_sets[index].lease.users); }

/* ADMISSION */

typedef struct { uint64_t offset, size; } Range;
typedef struct { uint32_t id; int reusable; Range resolved; } NamedTableBaseCell;
typedef struct { uint32_t ncells, kinds; const NamedTableBaseCell *cells; } NamedTableBase;
static int vk_exec_effects_read_allowed(uint64_t addr, uint64_t size) { return size && addr != 10; }

/* CONTINUATION */

int main(void) {
    PL.nsets = PL.regular_sets = 4;
    PL.descriptor_limit = 8;
    for (int i = 0; i < 4; i++) {
        PL.sets[i] = i + 1;
        sampler_sets[i].lease.users = 1;
    }
    PL.frame = gfx_counters.frames = 20;
    assert(sampler_named_spares_admit(1) == 1 && attempts == 1);
    assert(sampler_named_spares_admit(1) == 1 && attempts == 1);
    assert(sampler_set_eligible(4, 1) && !sampler_set_eligible(4, 0));
    assert(sampler_sets_available(0) == 3);
    sampler_sets[4].lease.users = 1;
    assert(sampler_named_spares_admit(3) == 3 && attempts == 4);
    assert(PL.named_spares == 4 && !sampler_sets_available(0));
    for (int i = 4; i < 8; i++) sampler_sets[i].lease.users = 1;
    assert(!sampler_named_spares_admit(1) && attempts == 4);
    PL.frame = gfx_counters.frames = 150;
    sampler_sets[4].lease.users = 0;
    assert(!sampler_overflow_collect(4));
    assert(!drops);
    assert(sampler_overflow_collect(2));
    assert(drops == 1 && PL.named_spares == 3 && PL.sets[5]);
    refused = 1;
    assert(!sampler_named_spares_admit(1) && attempts == 5 && PL.named_spare_denied == 1);
    assert(!sampler_named_spares_admit(1) && attempts == 5);
    assert(PL.sets[5] && sampler_sets[5].lease.users);
    refused = 0;
    gfx_counters.frames++;
    assert(sampler_named_spares_admit(1) == 1 && attempts == 6);
    assert(!sampler_overflow_collect(2));
    assert(drops == 1 && PL.sets[4]);

    const NamedTableBaseCell cells[] = {
        {1, 1, {9, 1}}, {2, 1, {3, 2}}, {3, 1, {10, 1}}, {64, 0, {1, 1}}, {65, 1, {2, 5}},
    };
    const NamedTableBase prefix = {5, 3, cells};
    const uint64_t changed[] = {UINT64_C(1) << 2, 0};
    uint64_t work[] = {14, 3};
    assert(!named_table_prefix_keep_installed(&prefix, 7, changed, work));
    assert(!named_table_prefix_keep_installed(&prefix, 3, NULL, work));
    assert(named_table_prefix_keep_installed(&prefix, 3, changed, work) == 2);
    assert(work[0] == 12 && work[1] == 1);
    puts("Named spare admission, compatibility isolation, lease protection, bounded warm retention and allocation fallback passed.");
    puts("Sparse continuation kept only clean exact typed cells, preserving changed, feedback and unproved cells for resolution.");
    return 0;
}
