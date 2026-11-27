#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int PlatMutex;
#define PLAT_MUTEX_INIT 0
#define PLAT_PATH_MAX 1024
static int locks;
static void plat_mutex_lock(PlatMutex *m) { assert((*m)++ == 0); ++locks; }
static void plat_mutex_unlock(PlatMutex *m) { assert(--(*m) == 0); }
static int plat_mutex_trylock(PlatMutex *m) {
    if (*m) return 0;
    plat_mutex_lock(m);
    return 1;
}
static const char *setting = "renderer-test.log";
static const char *cfg_get(const char *name) {
    assert(!strcmp(name, "NX2NAVI_RENDERER_FALLBACK_LOG"));
    return setting;
}
static const char *rt_log_path(void) { return NULL; }
static char result[28673];
static unsigned snapshots;
static int plat_file_write_cached(const char *path, const void *data, size_t size) {
    assert(!strcmp(path, setting) && size < sizeof result);
    memcpy(result, data, size);
    result[size] = 0;
    ++snapshots;
    return 1;
}
#include "vk_fallback_report.h"
#include "vk_fallback_report.inc"

int main(int argc, char **argv) {
    (void)argv;
    vk_fallback_report_flush();
    assert(!locks && !snapshots);
    if (argc > 1) {
        setting = "0";
        vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_WRITER_SCOPE}, 1, 1);
        fallback_report_frame(0);
        assert(!locks && !snapshots && !fallback_revision);
        return 0;
    }
    for (unsigned i = 0; i < 1000; ++i) {
        vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_UNPROVEN_IMAGE_COVERAGE,.program=i}, 1, i);
        vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_IMAGE_COPY_CUSTODY,.width=i}, 1, i);
    }
    assert(!locks);
    for (unsigned i = 0; i < 40; ++i)
        vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_HISTORICAL_VIEW,.cell=i}, 2, i);

    VkFallbackSite writer = {.kind=VK_FALLBACK_WRITER_SCOPE,.program=53,.operation=45,
        .shader_status=VK_FALLBACK_SHADER_BOUND,.shader_stage=5,.shader_key={0x2a,0x14},
        .writer_gate=VK_WRITER_GATE_CARRIER,.set=0,.binding=9};
    vk_fallback_report_note(writer, 5, 11);
    writer.program = 202;
    vk_fallback_report_note(writer, 6, 12);
    for (unsigned i = 0; i < 40; ++i) {
        writer.shader_key[1] = (uint8_t)(50+i);
        writer.writer_gate = VK_WRITER_GATE_HELPER;
        vk_fallback_report_note(writer, 7, i);
    }
    vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_WRITER_SCOPE,
        .writer_gate=VK_WRITER_GATE_COMPATIBILITY}, 8, 0);
    fallback_report_frame(0);
    assert(snapshots == 1);
    assert(strstr(result, "native-image-unproven-coverage count=1000 totals-only=1"));
    assert(strstr(result, "image-copy-native-custody count=1000 totals-only=1"));
    assert(strstr(result, "historical-texture-stand-in count=40 unlisted=24"));
    assert(strstr(result, "shader-writer-scope count=43 unlisted=10"));
    assert(strstr(result, "shader-writer-gate gate=additional-helper-write count=40"));
    assert(strstr(result, "shader-writer-gate gate=compatibility-dispatch count=1"));
    assert(strstr(result, "shader-writer-gate gate=storage-buffer-selected-carrier count=2"));
    assert(strstr(result, "shader-writer-scope count=2 program=53 op=45 set=0 binding=9"));
    assert(strstr(result, "shader_status=bound gate=storage-buffer-selected-carrier"));
    assert(!strstr(result, "native-image-unproven-coverage count=1 program"));
    fallback_report_frame(300);
    assert(snapshots == 1 && strstr(result, "snapshot=periodic"));
    vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_IMAGE_COPY_CUSTODY}, 22, 1);
    fallback_report_frame(301);
    assert(snapshots == 2);
    vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_IMAGE_COPY_CUSTODY}, 23, 1);
    fallback_report_frame(302);
    assert(snapshots == 2);
    vk_fallback_report_flush();
    assert(snapshots == 3 && strstr(result, "snapshot=final"));
    assert(strstr(result, "image-copy-native-custody count=1002 totals-only=1"));
    vk_fallback_report_flush();
    fallback_report_frame(800);
    assert(snapshots == 3);
    puts("Fallback flush fixture passed: explicit exit captures events since periodic snapshot, duplicate flush suppressed, no writes before initialization");
}
