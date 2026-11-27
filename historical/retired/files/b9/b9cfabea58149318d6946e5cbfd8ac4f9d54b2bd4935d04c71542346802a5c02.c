#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define GPU_BASE UINT64_C(0x8000000000)
enum { VK_NULL_HANDLE = 0, RC_REGISTRY_IMAGE = 0, VN_OUT_OBS_IMAGE = 2, VK_NATIVE_EFFECT_EXTENTS = 8 };
typedef struct { uint64_t address, size, image; uint32_t slot, kind; unsigned role; } VkNativeEffectOrigin;
typedef struct { uint64_t address, size, backing; } VkNativeEffectExtent;
typedef struct { VkNativeEffectOrigin items[12]; uint32_t count; } VkNativeEffectOrigins;
typedef struct {
    VkNativeEffectOrigins *origins;
    uint64_t topology;
    VkNativeEffectExtent extents[VK_NATIVE_EFFECT_EXTENTS];
    uint32_t count;
    int unknown;
} VkNativeEffectSet;
typedef struct { VkNativeEffectSet *native_effects; } EffectDeclaration;
typedef struct { uint64_t address, size; } DrawTargetRange;
typedef struct {
    uint64_t topology;
    uint32_t target_count, extent_count;
    DrawTargetRange targets[9];
    VkNativeEffectExtent extents[VK_NATIVE_EFFECT_EXTENTS];
} DrawTargetProjection;
typedef struct { DrawTargetProjection target_projection; } DrawCtx;
typedef struct { void *mem; struct { uint64_t size; } L; } tex_t;
typedef struct {
    DrawCtx *dc;
    struct { const tex_t *color[8], *depth; int n; } rt;
} VkExec;

static uint64_t topology = 1, projections, validations;
static int nvn_gpu_only(uint64_t address) { return address - GPU_BASE < (UINT64_C(64) << 30); }
static int vk_native_effect_topology_current(uint64_t expected) {
    validations++;
    return expected == topology;
}
static void vk_native_effect_note_typed(VkNativeEffectSet *set, uint64_t address, uint64_t size,
    uint64_t image, uint32_t slot, int kind, unsigned role) {
    projections++;
    if (set->unknown || !size) return;
    set->origins->items[set->origins->count++] = (VkNativeEffectOrigin){address, size, image, slot, kind, role};
    if (set->topology != topology || set->count == VK_NATIVE_EFFECT_EXTENTS) {
        set->unknown = 1;
        return;
    }
    set->extents[set->count++] = (VkNativeEffectExtent){address, size, topology};
}

#include "projection-under-test.inc"

static int project(VkExec *ex, VkNativeEffectSet *set, VkNativeEffectOrigins *origins, uint64_t revision) {
    *origins = (VkNativeEffectOrigins){0};
    *set = (VkNativeEffectSet){.origins = origins, .topology = revision};
    EffectDeclaration declaration = {.native_effects = set};
    return effect_target_projection(&declaration, ex);
}
static void verify(const VkNativeEffectSet *set, uint64_t size) {
    assert(set->count == 2 && !set->unknown && set->origins->count == 2);
    const VkNativeEffectOrigin *o = set->origins->items;
    assert(o[0].address == GPU_BASE + 4096 && o[1].address == GPU_BASE + 32768);
    assert(o[0].size == size && o[1].size == 4096 && o[0].role == VN_OUT_OBS_IMAGE);
    assert(set->extents[0].backing == set->topology && set->extents[1].backing == set->topology);
}
int main(void) {
    tex_t color = {.mem = (void *)(uintptr_t)(GPU_BASE + 4096), .L = {4096}};
    tex_t depth = {.mem = (void *)(uintptr_t)(GPU_BASE + 32768), .L = {4096}};
    DrawCtx context = {0};
    VkExec ex = {.dc = &context, .rt = {.color = {&color}, .depth = &depth, .n = 1}};
    VkNativeEffectSet set;
    VkNativeEffectOrigins origins;
    // Repeated output topology at an observed declaration-to-distinct-extent density. This fixture measures
    // avoided projection calls and lock validations, independently of the renderer and queue.
    for (uint32_t cohort = 0; cohort < 2684; ++cohort) {
        topology++;
        for (uint32_t draw = 0; draw < 83; ++draw) {
            assert(project(&ex, &set, &origins, topology));
            verify(&set, 4096);
        }
    }
    assert(projections == 5368 && validations == 220088);
    printf("Repeated-output fixture: 445544 baseline projection calls, %llu candidate projection calls, %llu cache validations\n",
           (unsigned long long)projections, (unsigned long long)validations);
    assert(project(&ex, &set, &origins, topology - 1) && set.unknown);
    color.L.size = 8192;
    assert(project(&ex, &set, &origins, topology));
    verify(&set, 8192);
    color.mem = (void *)(uintptr_t)4096;
    assert(!project(&ex, &set, &origins, topology) && !set.count && !origins.count);
    color.mem = (void *)(uintptr_t)(GPU_BASE + (UINT64_C(64) << 30) - 1);
    assert(!project(&ex, &set, &origins, topology));
    color.L.size = depth.L.size = 0;
    assert(project(&ex, &set, &origins, topology) && !set.count && !origins.count);
    return 0;
}
