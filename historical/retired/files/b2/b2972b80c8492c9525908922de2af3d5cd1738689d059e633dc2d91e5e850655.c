#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
typedef struct VkPipeInfo VkPipeInfo;
#include "../lane/runtime/vk_native_output.h"

static void expect(const int32_t control[4], const uint32_t group[3], uint32_t width, uint32_t height,
                   const VkNativeOutputCoverage *expected) {
    VkNativeOutputCoverage got;
    assert(vk_native_output_coverage(control, group, width, height, &got) == !!expected);
    if (!expected) return;
    assert(got.x == expected->x && got.y == expected->y && got.width == expected->width &&
           got.height == expected->height && got.full == expected->full);
}

int main(void) {
    const uint32_t game[3] = {162,68,1}, small[3] = {3,2,1}, short_launch[3] = {2,1,1};
    expect((int32_t[]){2579,1079,0,0},game,2580,1080,&(VkNativeOutputCoverage){0,0,2580,1080,1});
    expect((int32_t[]){2578,1079,0,0},game,2580,1080,&(VkNativeOutputCoverage){0,0,2579,1080,0});
    expect((int32_t[]){36,18,0,0},small,37,19,&(VkNativeOutputCoverage){0,0,37,19,1});
    expect((int32_t[]){35,16,1,2},small,37,19,&(VkNativeOutputCoverage){1,2,36,17,0});
    expect((int32_t[]){36,18,0,0},short_launch,37,19,&(VkNativeOutputCoverage){0,0,32,16,0});
    expect((int32_t[]){36,18,1,0},small,37,19,NULL);
    expect((int32_t[]){36,18,-1,0},small,37,19,NULL);
    expect((int32_t[]){-1,18,0,0},small,37,19,NULL);
    expect((int32_t[]){INT32_MAX,INT32_MAX,0,0},(uint32_t[]){UINT32_MAX,1,1},37,19,NULL);
    expect((int32_t[]){36,18,0,0},(uint32_t[]){3,2,2},37,19,NULL);
    puts("Exact p102 coverage controls passed");
    return 0;
}
