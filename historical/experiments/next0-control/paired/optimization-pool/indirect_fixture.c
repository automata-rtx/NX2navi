#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvn_hmap.h"

enum { VK_POOL_TEX = 32768, VK_POOL_SAMP = 4096, VK_POOL_KINDS = 16, POOL_LOG = 1 << 20 };
typedef uintptr_t VkImage, VkImageView, VkSampler, VkDescriptorPool, VkDescriptorSet;
typedef uintptr_t VkDescriptorSetLayout, VkBuffer, VmaAllocation, VkDeviceSize;
typedef struct { VkImage image; } VkNativeImageHold;
typedef struct { uint64_t upload_sequence; } TextureMaterialInstance;
typedef struct { struct { const TextureMaterialInstance *instance; } use; } Material;
typedef struct { VkNativeImageHold *native; Material *material; uint32_t refs; } VkTextureTableViewHold;
typedef struct { VkImage image; VkImageView view; VkTextureTableViewHold *hold; } TextureTableView;
typedef struct { uint64_t pool; uint32_t refs; } VkTextureTableCut;
typedef struct { uint64_t generation, pool_id, version, policy; uint32_t users; } VkSamplerSetLease;
typedef struct { uint64_t incarnation, revision; uint32_t count; VkSampler cells[8]; } NvnSamplerAuthored;
typedef struct { uint64_t revision; } SamplerPolicy;
typedef struct { const NvnSamplerAuthored *authored; SamplerPolicy policy; } SamplerSelection;
typedef struct { uint32_t id, history_standins; TextureTableView views[VK_POOL_KINDS]; } TextureTableCell;
typedef struct { TextureTableCell *cells; VkTextureTableCut *cut; uint32_t kinds, count; int full, replay, changed; uint64_t frame; } TextureTableRefresh;
typedef struct { VkSampler sampler; VkImageView imageView; uint32_t imageLayout; } VkDescriptorImageInfo;
typedef struct {
    unsigned sType; VkDescriptorSet dstSet; unsigned dstBinding, dstArrayElement, descriptorType, descriptorCount;
    const VkDescriptorImageInfo *pImageInfo;
} VkWriteDescriptorSet;
enum { VK_IMAGE_LAYOUT_GENERAL, VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE };
static struct { uintptr_t device; } context;
#define vk_ctx() (&context)
static struct { VkSampler samp; } Z = {100};
static struct {
    VkImage image[VK_POOL_KINDS * VK_POOL_TEX];
    VkImageView view[VK_POOL_KINDS * VK_POOL_TEX];
    uint64_t last[VK_POOL_KINDS * VK_POOL_TEX];
    uint32_t log[POOL_LOG];
    uint64_t logn, unjournaled_images;
} PL;
static struct { int installed; VkTextureTableCut *cut; VkTextureTableViewHold *holds[VK_POOL_KINDS * VK_POOL_TEX]; } named_table;
static uint64_t upload_submitted = 100;
static uint32_t marks_seen;
static uint64_t last_view;
static CRITICAL_SECTION upload_lock;

static void rt_fatal(const char *why) { fprintf(stderr, "%s\n", why); abort(); }
static uint64_t vk_texture_table_cut_pool(const VkTextureTableCut *cut) { return cut ? cut->pool : 0; }
static void vk_texture_table_view_hold_retain(VkTextureTableViewHold *hold) { if (hold) hold->refs++; }
static void vk_texture_table_cut_retain_locked(VkTextureTableCut *cut) { if (cut) cut->refs++; }
static void vk_texture_table_view_hold_release_locked(VkTextureTableViewHold *hold) { if (hold) { assert(hold->refs); hold->refs--; } }
static void vk_texture_table_cut_release_locked(VkTextureTableCut *cut) { if (cut) { assert(cut->refs); cut->refs--; } }
static int vk_native_image_hold_matches(const VkNativeImageHold *hold, VkImage image) { return hold && image && hold->image == image; }
static VkImageView named_table_default(uint32_t kind) { return UINT64_C(10000) + kind; }
static VkSampler vk_sampler_publication_cell_locked(const VkSampler *s, SamplerPolicy policy) { (void)policy; return *s; }
static void vk_texture_table_apply_indirect_mark_locked(VkTextureTableCut *cut, uint32_t logical, VkImage image,
                                                         VkTextureTableViewHold *hold) {
    assert(cut && logical < VK_POOL_TEX && image && hold);
    marks_seen++;
}
static void vk_upload_progress(uint64_t *submitted, uint64_t *completed) {
    EnterCriticalSection(&upload_lock);
    *submitted = upload_submitted;
    *completed = 0;
    LeaveCriticalSection(&upload_lock);
}
static __attribute__((noinline)) void vkUpdateDescriptorSets(uintptr_t device, unsigned n,
                    const VkWriteDescriptorSet *write, unsigned copies, void *unused) {
    (void)device;
    (void)copies;
    (void)unused;
    assert(n == 1 && write->descriptorCount == 1 && write->pImageInfo);
    last_view ^= write->pImageInfo->imageView + write->dstArrayElement;
}

#include "production.inc"

#include "candidate.inc"

enum { MAX_ROWS = 32, SLOT_CAP = 512, SAMPLES = 7, ITERATIONS = 1500 };
static TextureTableCell cells[MAX_ROWS];
static VkNativeImageHold images[MAX_ROWS][2], source_native = {9};
static Material material[MAX_ROWS][2];
static TextureMaterialInstance backing[MAX_ROWS][2];
static VkTextureTableViewHold holds[MAX_ROWS][2], source_hold = {&source_native, NULL, 0};
static NvnSamplerAuthored sampler = {1, 1, 0, {0}};
static SamplerSelection selection = {&sampler, {1}};
static VkTextureTableCut cut = {1, 1};
static uint64_t benchmark_sink;

static void init_arena(unsigned occupied, int wc) {
    assert(occupied <= INDIRECT_ROOT_WORDS);
    indirect_pool.root_stride = INDIRECT_ROOT_WORDS * sizeof(uint32_t);
    indirect_pool.marks_stride = INDIRECT_MARK_WORDS * sizeof(uint32_t);
    indirect_pool.pages_at = INDIRECT_ROOT_COUNT * indirect_pool.root_stride;
    indirect_pool.marks_at = indirect_pool.pages_at + INDIRECT_PAGE_COUNT * INDIRECT_PAGE_SIZE * sizeof(uint32_t);
    const size_t bytes = indirect_pool.marks_at + INDIRECT_ROOT_COUNT * indirect_pool.marks_stride;
    indirect_pool.mapped = VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT,
        PAGE_READWRITE | (wc ? PAGE_WRITECOMBINE : 0));
    if (!indirect_pool.mapped) { fprintf(stderr, "VirtualAlloc failed: %lu\n", GetLastError()); exit(2); }
    indirect_pool.current = indirect_pool.generations = indirect_pool.occupied_roots = 1;
    indirect_pool.root[0] = (IndirectRoot){.lease = {1, 1, 1, 1, 0}, .cut = &cut, .kinds = INDIRECT_IMAGE_KINDS};
    vk_texture_table_cut_retain_locked(&cut);
    indirect_pool.defaults = 1;
    indirect_pool.sparse_seed_done = 1;
    named_table.installed = 1;
    named_table.cut = &cut;
    for (uint32_t family = 0; family < INDIRECT_FAMILIES; ++family) {
        indirect_pool.slots[family] = calloc(SLOT_CAP, sizeof *indirect_pool.slots[family]);
        assert(indirect_pool.slots[family]);
        nvn_hm_init(&indirect_pool.slot_by_key[family], sizeof(IndirectSlotKey));
        for (unsigned i = 2; i + 1 < SLOT_CAP; ++i)
            indirect_pool.slots[family][i].next = i + 1;
        indirect_pool.free_slot[family] = 2;
        const IndirectSlotKey key = {.image = 9, .view = 11, .hold = &source_hold};
        indirect_pool.slots[family][1] = (IndirectSlot){.key = key, .index = 1, .refs = 1};
        vk_texture_table_view_hold_retain(&source_hold);
        nvn_hm_put(&indirect_pool.slot_by_key[family], &key, &indirect_pool.slots[family][1]);
        indirect_pool.occupied[family] = 1;
    }
    for (uint32_t i = 0; i < occupied; ++i) {
        const uint32_t family = i / INDIRECT_IMAGE_ROOTS;
        indirect_root_map(1)[i] = (i + 1) * INDIRECT_PAGE_SIZE;
        indirect_pool.page[i + 1] = (IndirectPage){.refs = 1, .family = family};
        indirect_pool.occupied_pages++;
        for (unsigned j = 0; j < INDIRECT_PAGE_SIZE; ++j)
            indirect_page_values(i + 1)[j] = 1;
        indirect_pool.slots[family][1].refs += INDIRECT_PAGE_SIZE;
    }
    indirect_pool.free_page = occupied + 1;
    for (uint32_t i = occupied + 1; i + 1 < INDIRECT_PAGE_COUNT; ++i)
        indirect_pool.page[i].next = i + 1;
}

static void release_arena(void) {
    assert(indirect_pool.occupied_roots == 1 && indirect_pool.current == 1);
    indirect_root_release(1);
    for (uint32_t family = 0; family < INDIRECT_FAMILIES; ++family) {
        indirect_slot_release(family, 1);
        assert(indirect_pool.occupied[family] == 0 && !indirect_pool.slot_by_key[family].n);
        free(indirect_pool.slot_by_key[family].keys);
        free(indirect_pool.slot_by_key[family].vals);
        free(indirect_pool.slots[family]);
    }
    assert(!indirect_pool.occupied_pages && !source_hold.refs && cut.refs == 1);
    assert(VirtualFree(indirect_pool.mapped, 0, MEM_RELEASE));
    memset(&indirect_pool, 0, sizeof indirect_pool);
}

static TextureTableRefresh make_plan(unsigned count, int failed) {
    assert(count <= MAX_ROWS && failed < (int)count);
    for (unsigned i = 0; i < count; ++i) {
        cells[i] = (TextureTableCell){.id = i * 65};
        for (unsigned k = 0; k < 2; ++k) {
            images[i][k].image = 200 + i * 2 + k;
            backing[i][k].upload_sequence = (int)i == failed && k == 0 ? 101 : 90;
            material[i][k].use.instance = &backing[i][k];
            holds[i][k] = (VkTextureTableViewHold){&images[i][k], &material[i][k], 0};
            cells[i].views[2 + k] = (TextureTableView){images[i][k].image, 1000 + i * 2 + k, &holds[i][k]};
        }
    }
    return (TextureTableRefresh){cells, &cut, INDIRECT_IMAGE_KINDS, count, 0, 0, count != 0, 1};
}

static void check_state(const TextureTableRefresh *plan, uint32_t root) {
    for (unsigned i = 0; i < plan->count; ++i)
        for (unsigned family = 0; family < 2; ++family)
            assert(indirect_view_matches(root, family, plan->cells[i].id, plan->cells[i].views[2 + family]));
}

static void correctness(void) {
    init_arena(820, 0);
    for (unsigned count = 1; count <= MAX_ROWS; count *= 2) {
        TextureTableRefresh plan = make_plan(count, -1);
        uint32_t a = indirect_prepare(&plan, &selection);
        assert(a > 1);
        indirect_pool.root[a - 1].lease.users = 1;
        uint32_t b = candidate_prepare(&plan, &selection);
        assert(b > 1 && a != b);
        indirect_pool.root[a - 1].lease.users = 0;
        check_state(&plan, a);
        check_state(&plan, b);
        indirect_root_release(a);
        indirect_root_release(b);
        for (unsigned fail = 0; fail < count; ++fail) {
            plan = make_plan(count, (int)fail);
            uint64_t orig_fail = indirect_pool.refused_unready;
            assert(!indirect_prepare(&plan, &selection));
            assert(!candidate_prepare(&plan, &selection));
            assert(indirect_pool.refused_unready == orig_fail + 2);
            assert(indirect_pool.occupied_roots == 1);
            for (unsigned i = 0; i < count; ++i)
                for (unsigned family = 0; family < 2; ++family)
                    assert(!holds[i][family].refs);
        }
        plan = make_plan(0, -1);
        assert(indirect_prepare(&plan, &selection) == 1);
        assert(candidate_prepare(&plan, &selection) == 1);
    }
    for (unsigned arm = 0; arm < 2; ++arm) {
        const uint32_t retired = indirect_root_clone(1);
        indirect_pool.root[retired - 1].cut = &cut;
        indirect_pool.root[retired - 1].kinds = INDIRECT_IMAGE_KINDS;
        indirect_pool.root[retired - 1].marked = 1;
        vk_texture_table_cut_retain_locked(&cut);
        indirect_root_marks(retired)[0] = 1;
        TextureTableRefresh plan = make_plan(1, 0);
        assert(!(arm ? candidate_prepare(&plan, &selection) : indirect_prepare(&plan, &selection)));
        assert(marks_seen == arm + 1 && !indirect_pool.root[retired - 1].lease.generation);
    }
    TextureTableRefresh plan = make_plan(1, 0);
    const uint32_t logical = 31, entry = 2 * VK_POOL_TEX + logical;
    PL.logn = PL.last[entry] = 1;
    PL.log[0] = entry;
    PL.image[entry] = cells[0].views[2].image;
    PL.view[entry] = cells[0].views[2].view;
    named_table.holds[entry] = cells[0].views[2].hold;
    assert(!indirect_prepare(&plan, &selection));
    assert(!candidate_prepare(&plan, &selection));
    assert(!holds[0][0].refs);
    const uint64_t clone_count = indirect_pool.clones;
    test_preflight_enabled = 0;
    assert(!candidate_prepare(&plan, &selection));
    assert(indirect_pool.clones == clone_count + 1);
    test_preflight_enabled = 1;
    upload_submitted = 101;
    uint32_t root = indirect_prepare(&plan, &selection);
    assert(root > 1 && indirect_view_matches(root, 0, logical, cells[0].views[2]));
    check_state(&plan, root);
    indirect_root_release(root);
    root = candidate_prepare(&plan, &selection);
    assert(root > 1 && indirect_view_matches(root, 0, logical, cells[0].views[2]));
    check_state(&plan, root);
    indirect_root_release(root);
    upload_submitted = 100;
    PL.logn = PL.last[entry] = 0;
    release_arena();
    puts("Production and precheck agree on all synthetic decisions, image/view/hold matches and cleanup checks");
}

typedef uint32_t (*Prepare)(const TextureTableRefresh *, const SamplerSelection *);

static LONGLONG now_ticks(void) { LARGE_INTEGER value; QueryPerformanceCounter(&value); return value.QuadPart; }

static double measure(Prepare prepare, TextureTableRefresh plan, LONGLONG freq, unsigned iterations) {
    uint32_t last_root = 0;
    const LONGLONG start = now_ticks();
    for (unsigned i = 0; i < iterations; ++i) {
        if (last_root > 1) indirect_root_release(last_root);
        last_root = prepare(&plan, &selection);
        benchmark_sink += last_root;
    }
    const LONGLONG stop = now_ticks();
    if (last_root > 1) indirect_root_release(last_root);
    return (double)(stop - start) * 1e9 / freq / iterations;
}

static int order_double(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void benchmark(int wc) {
    LARGE_INTEGER freq;
    assert(QueryPerformanceFrequency(&freq));
    const unsigned occupancies[] = {256, 768, 1024};
    const unsigned lengths[] = {0, 1, 8, 32};
    const unsigned iterations = wc ? 50 : ITERATIONS;
    puts("write_combine,active_pages,plan_cells,first_unready_cell,old_ns,new_ns,old_minus_new_ns,delta_p20,delta_p80");
    for (unsigned d = 0; d < sizeof occupancies / sizeof *occupancies; ++d) {
        init_arena(occupancies[d], wc);
        for (unsigned c = 0; c < sizeof lengths / sizeof *lengths; ++c) {
            const unsigned count = lengths[c];
            const int failed_cases[] = {-1, 0, (int)count - 1};
            const unsigned n = count > 1 ? 3 : count ? 2 : 1;
            for (unsigned f = 0; f < n; ++f) {
                const int failed = failed_cases[f];
                const TextureTableRefresh plan = make_plan(count, failed);
                double times[2][SAMPLES], delta[SAMPLES];
                measure(indirect_prepare, plan, freq.QuadPart, iterations);
                measure(candidate_prepare, plan, freq.QuadPart, iterations);
                for (unsigned iteration = 0; iteration < SAMPLES; ++iteration) {
                    for (unsigned slot = 0; slot < 2; ++slot) {
                        const unsigned measure_arm = slot ^ (iteration & 1);
                        Prepare prep = measure_arm ? candidate_prepare : indirect_prepare;
                        times[measure_arm][iteration] = measure(prep, plan, freq.QuadPart, iterations);
                    }
                    delta[iteration] = times[0][iteration] - times[1][iteration];
                }
                qsort(delta, SAMPLES, sizeof *delta, order_double);
                for (unsigned i = 0; i < 2; ++i) qsort(times[i], SAMPLES, sizeof *delta, order_double);
                printf("%d,%u,%u,%d,%.1f,%.1f,%.1f,%.1f,%.1f\n",
                        wc, occupancies[d], count, failed, times[0][SAMPLES/2], times[1][SAMPLES/2],
                        delta[SAMPLES/2], delta[1], delta[SAMPLES-2]);
            }
        }
        release_arena();
    }
    assert(benchmark_sink && last_view < UINT64_MAX);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    setvbuf(stdout, NULL, _IONBF, 0);
    InitializeCriticalSection(&upload_lock);
    if (!strcmp(argv[1], "check")) correctness();
    else benchmark(!strcmp(argv[1], "benchmark-wc"));
    DeleteCriticalSection(&upload_lock);
}
