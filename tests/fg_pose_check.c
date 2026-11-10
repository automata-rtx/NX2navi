// Compile with the runtime's Vulkan headers. This exercises the draw-time history without a GPU or the game.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vk_exec.h"
#include "host.h"

#define NVN_STAGE_VS 0
static struct { VkPipeState st; } B;
static struct { uint32_t ubo_max, ubo_align; } LIM = {65536, 16};
static unsigned char uniforms[1024], indices[6] = {0, 0, 1, 0, 2, 0};
static int readable = 1;

void rt_log(const char *msg, ...) { (void)msg; }
uint32_t gfx_shader_inputs(const GfxShader *s, GfxShaderIo io[32]) { (void)s; (void)io; return 1; }
const uint8_t *vk_usnap_map(void) { return uniforms; }
int vk_usnap_find(uint64_t addr, uint64_t n, uint64_t align, VkDescriptorBufferInfo *b) {
    if (!addr || addr >= sizeof uniforms || n > sizeof uniforms - addr || addr % align) return 0;
    b->offset = addr;
    return 1;
}
int vk_usnap_read(uint64_t addr, uint64_t n, void *out) {
    if (!readable || addr != 1 || n != sizeof indices) return 0;
    memcpy(out, indices, n);
    return 1;
}
#include "vk_fg_pose.inc"

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--catalog")) {
        assert(pose_enabled());
        unsigned counts[5] = {0};
        for (int i = 0; i < pose_count; ++i) ++counts[pose_ranges[i].actor];
        for (int i = 1; i <= 4; ++i) assert(counts[i]);
        printf("Loaded child %u, adult %u, Navi %u and cutscene Navi %u index ranges\n",
               counts[1], counts[2], counts[3], counts[4]);
        return 0;
    }
    PoseRange *link = &pose_ranges[0], *navi = &pose_ranges[1];
    pose_count = 2;
    link->count = 3;
    link->width = 2;
    link->actor = 1;
    link->hash = 0x37f11cf1d36d7afeull; // FNV-1a of the six synthetic index bytes above
    navi->count = 6;
    navi->actor = 3;
    p_draw_idx d = {.ibuf = 1, .itype = NVN_INDEX_TYPE_UNSIGNED_SHORT, .count = 3};
    assert(pose_match(&d) == link);
    indices[0] = 1;
    assert(!pose_match(&d));
    indices[0] = 0;
    readable = 0;
    assert(!pose_match(&d));
    VkExec ex = {0};
    B.st.vattr[0] = 1; // location zero reads stream zero
    ex.depth.image = (VkImage)(uintptr_t)64;
    ex.vbuf[0] = (NVNbufferRange){64, 512};
    ex.ubo[0][0] = (p_bind_buf){.addr = 16, .size = 16};
    ex.ubo[0][1] = (p_bind_buf){.addr = 32, .size = 16};
    ex.ubo[0][3] = (p_bind_buf){.addr = 48, .size = 16};
    float dir = 1.0f;
    memcpy(uniforms + 48, &dir, 4);
    const uint32_t banks = (1u << 3) | (1u << 4) | (1u << 6);
    assert(!pose_previous(link, &ex, &d, 10, banks));
    uniforms[48] = 127;
    assert(!pose_previous(navi, &ex, &d, 10, banks));
    pose_select(10, 16, ex.depth.image);

    ex.ubo[0][3].addr = 80;
    dir = -1.0f;
    memcpy(uniforms + 80, &dir, 4);
    ActorPose *old = pose_previous(link, &ex, &d, 11, banks);
    assert(old && old->bytes[32] != 127);
    float old_dir;
    memcpy(&old_dir, old->bytes + 32, 4);
    assert(old_dir == 1.0f);
    old = pose_previous(navi, &ex, &d, 11, banks);
    assert(old && old->bytes[32] == 127);
    assert(!pose_previous(navi, &ex, &d, 11, banks)); // identical repeated draw
    assert(!navi->history[1].ambiguous);
    uniforms[80] ^= 1;
    assert(!pose_previous(navi, &ex, &d, 11, banks)); // different pose at the same address
    pose_select(11, 16, ex.depth.image);
    assert(!navi->history[1].selected);
    assert(!pose_previous(navi, &ex, &d, 12, banks));
    old = pose_previous(link, &ex, &d, 12, banks);
    assert(old);
    memcpy(&old_dir, old->bytes + 32, 4);
    assert(old_dir == -1.0f);
    pose_select(12, 96, ex.depth.image); // this view was not selected by the scene
    assert(!pose_previous(link, &ex, &d, 13, banks));
    pose_select(13, 16, ex.depth.image);
    assert(!pose_previous(link, &ex, &d, 15, banks)); // skipped a frame
    pose_select(15, 16, ex.depth.image);
    ex.vbuf[0].address++;
    assert(!pose_previous(link, &ex, &d, 16, banks));
    pose_select(16, 16, ex.depth.image);
    ex.ubo[0][3].addr = 4096;
    assert(!pose_previous(link, &ex, &d, 17, banks)); // unavailable skeleton
    pose_select(17, 16, ex.depth.image);
    assert(!link->history[1].selected);
    pose_shutdown();
    puts("Pose history and index matching passed");
    return 0;
}
