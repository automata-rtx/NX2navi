#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef uintptr_t VkImage;

#include "resource_core_backing.h"
#include "../lane/runtime/vk_native_effects.h"
typedef int PlatMutex;
#define PLAT_MUTEX_INIT 0
#define plat_mutex_lock(p) ((void)(p))
#define plat_mutex_unlock(p) ((void)(p))
#define rt_fatal(...) abort()
RcRegistry *rc_registry_runtime(void) { return NULL; }
int rc_registry_position_open(RcRegistry *r, RcRegistryPosition p) { (void)r; return p.scene != 0; }
static uint64_t topology = 1;
uint64_t vk_native_effect_topology(void) { return topology; }

#include "../lane/runtime/vk_native_effect_history.inc"

static const RcInterval range = {1000, 71, {19, 320, 64}};
static const uint64_t owner = 31;
static uint64_t batch = 77;
static const VkImage image = 41;

static void cut(uint64_t scene, uint64_t ordinal, int writes, int unknown) {
    VkNativeEffectSet set = {.topology = topology, .unknown = unknown};
    if (writes == 1) set.extents[set.count++] = (VkNativeEffectExtent){range.range, image, 3};
    if (writes == 2) set.extents[set.count++] = (VkNativeEffectExtent){{19, 355, 2}, 0, 0};
    if (writes == 3) set.extents[set.count++] = (VkNativeEffectExtent){{19, 400, 2}, 0, 0};
    if (writes == 4) {
        set.extents[set.count++] = (VkNativeEffectExtent){range.range, image, 3};
        set.extents[set.count++] = (VkNativeEffectExtent){{19, 355, 2}, 0, 0};
    }
    vk_native_effect_publish((RcRegistryPosition){scene, ordinal}, &set);
}

static VkNativeEffectResult query(RcInterval region, uint64_t scene, uint64_t ordinal) {
    VkImage picked = 0;
    uint64_t who = 0, part = 0;
    RcRegistryPosition writer = {0};
    VkNativeEffectResult result = vk_native_output_candidate(region, (RcRegistryPosition){scene, ordinal},
                                                             &writer, &picked, &who, &part);
    if (result == VK_NATIVE_EFFECT_READY)
        assert(picked == image && who == owner && part == batch && writer.scene && writer.ordinal);
    return result;
}

int main(void) {
    vk_native_effect_begin(1);
    cut(1,3,2,0);
    cut(1,5,1,0);
    assert(vk_native_effect_writer_check(range.range,(RcRegistryPosition){1,5},image,3) == VK_NATIVE_EFFECT_READY);
    assert(vk_native_output_watch(range,(RcRegistryPosition){1,5},image,owner,batch));
    cut(1,7,0,0);
    assert(query(range,1,7) == VK_NATIVE_EFFECT_READY);
    vk_native_effect_begin(2);
    cut(2,3,3,0);
    cut(2,5,0,0);
    assert(query(range,2,5) == VK_NATIVE_EFFECT_READY);
    cut(2,7,2,0);  // A later declared physical alias revokes subsequent originals only.
    assert(query(range,2,5) == VK_NATIVE_EFFECT_READY);
    assert(query(range,2,7) == VK_NATIVE_EFFECT_CONFLICT);
    cut(2,9,4,0);
    assert(vk_native_effect_writer_check(range.range,(RcRegistryPosition){2,9},image,3) == VK_NATIVE_EFFECT_CONFLICT);
    cut(2,11,1,0);
    assert(vk_native_output_watch(range,(RcRegistryPosition){2,11},image,owner,batch));
    cut(2,13,0,0);
    assert(query(range,2,13) == VK_NATIVE_EFFECT_READY);
    RcInterval remap = range;
    ++remap.mapping;
    assert(query(remap,2,13) == VK_NATIVE_EFFECT_NO_EXACT_WRITER);
    vk_native_effect_begin(3);
    cut(3,3,0,1);
    assert(query(range,3,3) == VK_NATIVE_EFFECT_UNKNOWN);
    cut(3,5,1,0);
    assert(vk_native_output_watch(range,(RcRegistryPosition){3,5},image,owner,batch));
    cut(3,7,0,0);
    assert(query(range,3,7) == VK_NATIVE_EFFECT_READY);
    vk_native_output_revoke(image,(RcRegistryPosition){0});
    assert(query(range,3,7) == VK_NATIVE_EFFECT_UNKNOWN);
    cut(3,9,1,0);
    assert(vk_native_output_watch(range,(RcRegistryPosition){3,9},image,owner,batch));
    vk_native_effect_begin(4);
    cut(4,5,0,0);
    assert(query(range,4,5) == VK_NATIVE_EFFECT_UNSEALED);
    vk_native_effect_begin(5);
    cut(5,3,1,0);
    cut(5,5,2,0);
    assert(vk_native_output_watch(range,(RcRegistryPosition){5,3},image,owner,batch));
    assert(query(range,5,5) == VK_NATIVE_EFFECT_CONFLICT);  // Includes declarations made ahead of the writer.
    vk_native_effect_begin(6);
    cut(6,3,1,0);
    assert(vk_native_output_watch(range,(RcRegistryPosition){6,3},image,owner,batch));
    cut(6,5,0,0);
    ++topology;
    assert(query(range,6,5) == VK_NATIVE_EFFECT_TOPOLOGY);
    vk_native_effect_begin(7);
    cut(7,3,1,0);
    assert(vk_native_output_watch(range,(RcRegistryPosition){7,3},image,owner,batch));
    cut(7,5,0,0);
    assert(query(range,7,5) == VK_NATIVE_EFFECT_READY);
    vk_native_effect_begin(7);
    cut(7,3,1,0);
    cut(7,5,0,0);
    assert(query(range,7,5) == VK_NATIVE_EFFECT_UNSEALED);
    ++batch;
    assert(vk_native_output_watch(range,(RcRegistryPosition){7,3},image,owner,batch));
    assert(query(range,7,5) == VK_NATIVE_EFFECT_READY);
    puts("Native writer and cross-batch original order controls passed");
    return 0;
}
