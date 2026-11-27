#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <windows.h>

#include "nvn_hmap.h"

typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t backing, offset, size; } RcSourceRange;
typedef uintptr_t VkImage;
typedef struct { VkImage image; uint64_t addr; int gone, gpu_owned; } VkTexImage;
typedef struct { void *mem; struct { int target; } d; struct { uint64_t size; } L; } tex_t;
typedef struct { const tex_t *tex; VkImage image; const VkTexImage *img; } VkExecTarget;
typedef struct VkExec { uint32_t pass_serial, pass_ncolor; VkExecTarget color[8], depth; } VkExec;
typedef struct {
    RcRegistryPosition position;
    uint64_t source_serial, registration, mapping;
    uintptr_t entry;
    uint32_t pass;
    int slot;
    uint16_t type;
} VkCpuSampleFeedbackProof;
typedef struct Tex Tex;
struct Tex { VkTexImage pub; Tex *next_at; int material_writable, superseded, overwritten; };
typedef struct {
    tex_t t;
    uint64_t cpu_sample_mapping;
    int cpu_sample_astc_policy, has_view;
    struct { int set_target, target; } v;
    unsigned cgen;
    Tex *ce;
} TexSlot;
typedef struct { uint64_t addr; uint64_t descriptor[8]; } TexKey;
enum { VK_NULL_HANDLE = 0, NVN_TEXTURE_TARGET_2D_ARRAY = 2, NVN_TEXTURE_TARGET_3D = 3 };
static RcRegistryPosition position = {45, 4};
static uint64_t source_serial = 3, mapping_serial = 1, sinfo[] = {UINT64_C(1234) << 16};
static TexSlot tslots[] = {{.t = {.mem = (void *)0x10000, .L = {4096}}, .cpu_sample_mapping = 1}};
static unsigned agen[] = {12};
static nvn_hmap by_key, by_addr;
static int eligible = 1;
static Tex object = {.pub = {10, 0x10000}}, alternate = {.pub = {11, 0x10000}};
static Tex *owner = &object, *alias = &object;
static unsigned visits, mapping_checks;

static int vk_cpu_sample_candidate_locked(int id) { return id == 0 && eligible; }
static int vk_cpu_sample_direct_type(uint16_t type) { return type == 3 || type == 4 || type == (3 | 0x100); }
static uint64_t vk_texture_table_source_serial_locked(void) { return source_serial; }
static uint64_t mem_mapping_serial(void) { return mapping_serial; }
static RcRegistryPosition vk_exec_resource_position(void) { return position; }
static int rc_registry_position_compare(RcRegistryPosition a, RcRegistryPosition b) {
    return a.scene != b.scene || a.ordinal != b.ordinal;
}
static int rc_registry_position_valid(RcRegistryPosition p) { return p.scene && p.ordinal; }
static int mem_mapping_range_unchanged(uint64_t addr, uint64_t size, uint64_t revision) {
    ++mapping_checks;
    return addr && size && revision == mapping_serial;
}
static void make_key(const tex_t *t, TexKey *key) { *key = (TexKey){.addr = (uintptr_t)t->mem}; }
static __attribute__((noinline)) Tex *counted_get(const nvn_hmap *table, const void *key) {
    ++visits;
    return nvn_hm_get(table, key);
}
static int rc_range_valid(RcSourceRange range) { return range.backing && range.size; }
static int rc_range_overlap(RcSourceRange a, RcSourceRange b) {
    return a.backing == b.backing && a.offset < b.offset + b.size && b.offset < a.offset + a.size;
}

#define nvn_hm_get counted_get
#define cpu_sample_attachment_disjoint baseline_attachment_disjoint
#define cpu_sample_feedback_slot_locked baseline_feedback_slot_locked
#define vk_cpu_sample_feedback_disjoint_locked baseline_feedback_locked
#include "baseline_feedback.inc"
#undef vk_cpu_sample_feedback_disjoint_locked
#undef cpu_sample_feedback_slot_locked
#undef cpu_sample_attachment_disjoint
#include "production_feedback.inc"

static uint64_t tick(void) {
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

static void compare(VkExec *exec, VkCpuSampleFeedbackProof *proof, int expected) {
    Tex *selected = NULL;
    assert(baseline_feedback_locked(0, 3, exec) == expected);
    assert(cpu_sample_feedback_slot_locked(0, 3, exec, proof, &selected) == expected);
    if (expected) assert(selected == owner);
}

int main(void) {
    VkExec exec = {.pass_serial = 7};
    VkCpuSampleFeedbackProof proof = {0};
    const unsigned iterations = 100000;
    TexKey key;
    make_key(&tslots[0].t, &key);
    nvn_hm_init(&by_key, sizeof key);
    nvn_hm_init(&by_addr, sizeof key.addr);
    nvn_hm_put(&by_key, &key, owner);
    nvn_hm_put(&by_addr, &key.addr, alias);
    for (unsigned i = 0; i < 4096; ++i) {
        TexKey filler = {.addr = 0x40000ull + i * 4096ull};
        nvn_hm_put(&by_key, &filler, &object);
        nvn_hm_put(&by_addr, &filler.addr, &object);
    }
    uint64_t start = tick();
    for (unsigned i = 0; i < iterations; ++i) {
        assert(baseline_feedback_locked(0, 3, &exec));
        assert(baseline_feedback_locked(0, 3, &exec));
        assert(baseline_feedback_locked(0, 3, &exec));
        // The old texture preparation looked up the selected entry and its address chain once more.
        assert(nvn_hm_get(&by_key, &key) == nvn_hm_get(&by_addr, &key.addr));
    }
    uint64_t before_time = tick() - start;
    const unsigned before_visits = visits, before_mappings = mapping_checks;
    visits = mapping_checks = 0;
    start = tick();
    for (unsigned i = 0; i < iterations; ++i) {
        position.ordinal += 2;
        Tex *selected = NULL;
        assert(vk_cpu_sample_feedback_disjoint_locked(0, 3, &exec, &proof));
        assert(vk_cpu_sample_feedback_disjoint_locked(0, 3, &exec, &proof));
        assert(cpu_sample_feedback_slot_locked(0, 3, &exec, &proof, &selected) && selected == owner);
    }
    uint64_t after_time = tick() - start;
    assert(before_visits == 8 * iterations && visits == 2 * iterations);
    assert(before_mappings == 3 * iterations && mapping_checks == iterations);
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    printf("Alias map visits %u -> %u, mapping checks %u -> %u, fixture %.3f -> %.3f ms\n",
        before_visits, visits, before_mappings, mapping_checks, 1000.0 * before_time / frequency.QuadPart,
        1000.0 * after_time / frequency.QuadPart);

    object.material_writable = 1; // This can change without bumping the candidate chain serial.
    compare(&exec, &proof, 0);
    object.material_writable = 0;
    compare(&exec, &proof, 1);
    tslots[0].ce = &alternate;
    tslots[0].cgen = agen[0];
    compare(&exec, &proof, 0);
    tslots[0].ce = NULL;
    exec.depth = (VkExecTarget){&tslots[0].t, object.pub.image, &object.pub};
    compare(&exec, &proof, 0);
    exec.depth.image = 0;
    alias = &alternate;
    nvn_hm_put(&by_addr, &key.addr, alias);
    ++source_serial;
    compare(&exec, &proof, 0);
    owner = &alternate;
    nvn_hm_put(&by_key, &key, owner);
    ++source_serial;
    compare(&exec, &proof, 1);
    mapping_serial++;
    compare(&exec, &proof, 0);
    tslots[0].cpu_sample_mapping = mapping_serial;
    compare(&exec, &proof, 1);
    ++exec.pass_serial;
    compare(&exec, &proof, 1);
    sinfo[0] += UINT64_C(1) << 16;
    compare(&exec, &proof, 1);
    source_serial = UINT64_MAX;
    compare(&exec, &proof, 1);
    eligible = 0;
    compare(&exec, &proof, 0);
    free(by_key.keys); free(by_key.vals); free(by_addr.keys); free(by_addr.vals);
    puts("PASS same-operation production feedback differential");
}
