#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int PlatMutex;
#define PLAT_MUTEX_INIT 0
#define PLAT_PATH_MAX 1024
static void plat_mutex_lock(PlatMutex *m) { assert((*m)++ == 0); }
static void plat_mutex_unlock(PlatMutex *m) { assert(--(*m) == 0); }
static const char *setting, *main_log;
static const char *cfg_get(const char *name) {
    assert(!strcmp(name, "NX2NAVI_RENDERER_FALLBACK_LOG"));
    return setting;
}
static const char *rt_log_path(void) { return main_log; }
static char snapshot[16385];
static int writes;
static int plat_file_write_cached(const char *path, const void *data, size_t size) {

    assert(!strcmp(path, "render-test.log") && size < sizeof snapshot);
    memcpy(snapshot, data, size);
    snapshot[size] = 0;
    ++writes;
    return 1;
}
#include "vk_fallback_report.h"
#include "vk_fallback_report.inc"

int main(int argc, char **argv) {
    (void)argv;
    if (argc > 1) {
        setting = "0";
        for (int i=0;i<1000;++i)
            vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_WRITER_SCOPE}, 1, 1);
        fallback_report_frame(0);
        assert(writes == 0 && fallback_revision == 0 && fallback_rows_used == 0 && fallback_report_mode == 1);
        puts("disabled report bypassed aggregation");
        return 0;
    }
    char path[128];
    assert(!fallback_report_path(path, sizeof path));
    main_log = "some\\logs\\nx2navi.log";
    assert(fallback_report_path(path, sizeof path) && !strcmp(path, "some\\logs\\renderer-fallbacks.log"));
    setting = "0";
    assert(!fallback_report_path(path, sizeof path));
    setting = "render-test.log";
    assert(fallback_report_path(path, sizeof path) && !strcmp(path, setting));

    VkFallbackSite coverage = {.kind=VK_FALLBACK_UNPROVEN_IMAGE_COVERAGE,.program=14070,.width=573,.height=240,.depth=1};
    for (unsigned i=0;i<1001;i++) vk_fallback_report_note(coverage, 4, 10+i);
    VkFallbackSite writer = {.kind=VK_FALLBACK_WRITER_SCOPE,.program=70,.shader_status=VK_FALLBACK_SHADER_DECLARED,
                              .shader_stage=5,.shader_key={0xcb,0x6a}};
    vk_fallback_report_note(writer, 5, 13);
    writer.shader_key[1] = 0x7b;
    vk_fallback_report_note(writer, 8, 14);
    for (unsigned i=0;i<52;i++)
        vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_HISTORICAL_VIEW,.program=98,.cell=i,.format=64}, 8, i);
    vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_IMAGE_COPY_CUSTODY,.format=126}, 9, 31);
    fallback_report_frame(0);
    assert(writes == 1);
    assert(strstr(snapshot, "native-image-unproven-coverage count=1001 unlisted=0"));
    assert(strstr(snapshot, "historical-texture-stand-in count=52 unlisted=7"));
    assert(strstr(snapshot, "image-copy-native-custody count=1 unlisted=1"));
    assert(strstr(snapshot, "shader-writer-scope count=2 unlisted=0"));
    assert(strstr(snapshot, "shader_stage=5 shader=cb6a"));
    assert(strstr(snapshot, "shader_stage=5 shader=cb7b"));
    assert(strstr(snapshot, "count=1001 program=14070 op=0"));
    assert(strstr(snapshot, "extent=573x240x1 reason=0 first_scene=4 first_ordinal=10"));
    vk_fallback_report_note(coverage, 99, 200);
    fallback_report_frame(299);
    assert(writes == 1);
    fallback_report_frame(300);
    assert(writes == 2 && strstr(snapshot, "coverage count=1002 unlisted=0"));
    fallback_report_shutdown();
    assert(writes == 2);
    fprintf(stdout,"fallback report checks passed: bounded rows, type separation, dedup counts, default and explicit paths, snapshot cadence\n");
}
