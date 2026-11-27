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

static int sampler_set_eligible(int index, int named) {
    if (index < PL.regular_sets) return 1;
    return named == (PL.named_spare_until[index] != 0);
}

static int sampler_overflow_admit(int named, uint64_t frame) {
    unsigned allocated = 0;
    for (int i = 0; i < PL.nsets; i++) allocated += PL.sets[i] != VK_NULL_HANDLE;
    if (allocated >= PL.descriptor_limit) return -1;
    int index = PL.regular_sets;
    while (index < PL.nsets && PL.sets[index]) index++;
    if (index == POOL_SETS) return -1;
    VkResult r = pool_alloc_sets(PL.layout, 1, PL.marks != VK_NULL_HANDLE, &PL.overflow[index], &PL.sets[index]);
    if (r != VK_SUCCESS) {
        PL.sets[index] = VK_NULL_HANDLE;
        PL.overflow[index] = VK_NULL_HANDLE;
        if (!named || r == VK_ERROR_DEVICE_LOST) rt_fatal("vk: sampler descriptor overflow allocation failed (%d)", (int)r);
        PL.named_spare_denied++;
        PL.named_spare_retry_frame = frame + 1;
        return -1;
    }
    if (index == PL.nsets) PL.nsets++;
    PL.set_rebuild[index] = 1;
    if (named) {
        PL.named_spare_until[index] = frame + POOL_NAMED_IDLE_FRAMES;
        PL.named_spares++;
        PL.named_spare_admits++;
    }
    pool_mark_set(PL.sets[index]);
    return index;
}

static int sampler_overflow_collect(int keep) {
    int changed = 0;
    for (int i = PL.regular_sets; i < PL.nsets; i++) {
        if (i == keep || !PL.sets[i] || __atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE)) continue;
        if (PL.named_spare_until[i] && PL.frame < PL.named_spare_until[i]) continue;
        named_marks_destroy(i, 0);
        vk_texture_publication_release(PL.publication[i]);
        PL.publication[i] = NULL;
        vkDestroyDescriptorPool(vk_ctx()->device, PL.overflow[i], NULL);
        PL.overflow[i] = VK_NULL_HANDLE;
        PL.sets[i] = VK_NULL_HANDLE;
        PL.set_fence[i] = PL.set_synced[i] = 0;
        if (PL.named_spare_until[i]) PL.named_spares--;
        PL.named_spare_until[i] = 0;
        sampler_publication_reset(i);
        changed = 1;
    }
    while (PL.nsets > PL.regular_sets && !PL.sets[PL.nsets - 1]) PL.nsets--;
    return changed;
}


static int sampler_sets_available(int named) {
    int available = 0;
    unsigned allocated = 0;
    for (int i = 0; i < PL.nsets; ++i) {
        if (!PL.sets[i]) continue;
        allocated++;
        available += sampler_set_eligible(i, named) &&
            !__atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE);
    }
    // Compatibility can still allocate on demand at bind. Named draws reserve real sets before
    // recording so an allocation failure can use the ordered continuation.
    if (!named) available += (int)(PL.descriptor_limit - allocated);
    return available;
}

static int sampler_named_spares_admit(int need) {
    int available = sampler_sets_available(1);
    if (available >= need || PL.named_spares >= POOL_NAMED_SPARES) return available;
    static int mode;
    if (!mode) mode = rt_knob("NAMED_DESCRIPTOR_SPARES", "1") ? 2 : 1;
    if (mode != 2) return available;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    while (available < need && PL.named_spares < POOL_NAMED_SPARES && frame >= PL.named_spare_retry_frame) {
        if (sampler_overflow_admit(1, frame) < 0) break;
        available++;
    }
    return available;
}



typedef struct { uint64_t offset, size; } Range;
typedef struct { uint32_t id; int reusable; Range resolved; } NamedTableBaseCell;
typedef struct { uint32_t ncells, kinds; const NamedTableBaseCell *cells; } NamedTableBase;
static int vk_exec_effects_read_allowed(uint64_t addr, uint64_t size) { return size && addr != 10; }

static uint32_t named_table_prefix_keep_installed(const NamedTableBase *prefix, uint32_t kinds,
                                                 const uint64_t *dirty, uint64_t *work) {
    if (!dirty || prefix->kinds != kinds) return 0;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < prefix->ncells; ++i) {
        const NamedTableBaseCell *cell = &prefix->cells[i];
        const uint32_t word = cell->id / 64;
        const uint64_t bit = UINT64_C(1) << (cell->id % 64);
        if (!cell->reusable || (dirty[word] & bit) || !(work[word] & bit) ||
                !vk_exec_effects_read_allowed(cell->resolved.offset, cell->resolved.size)) continue;
        work[word] &= ~bit;
        kept++;
    }
    return kept;
}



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

