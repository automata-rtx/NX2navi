#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_POOL_TEX 32768
#define VK_POOL_KINDS 16
#define POOL_SETS 8

#include "resource_core_registry.h"
#include "vk_pool_frontier.h"

typedef uintptr_t VkImage, VkImageView;
typedef unsigned VkTextureTableCut;
typedef struct { unsigned refs; } VkNativeImageHold;
typedef struct { void *ranges; } TextureTableWatch;
typedef struct TextureTableRefresh TextureTableRefresh;
typedef struct { unsigned astc_policy, uses; } VkCpuSampleRead;
typedef struct { VkCpuSampleRead read; } CpuDrawSample;
typedef struct {
    TextureTableRefresh *table_retry;
    CpuDrawSample cpu_samples[2];
    uint32_t cpu_sample_count;
    int cpu_sample_retry;
} DrawCtx;
typedef struct { DrawCtx *dc; } VkExec;
enum { VK_TEXTURE_SAMPLE_READY = 1, VK_TEXTURE_SAMPLE_DEFERRED = 2 };

static void vk_native_image_retain(VkNativeImageHold *hold) { if (hold) hold->refs++; }
static void vk_native_image_release(VkNativeImageHold *hold) { assert(hold && hold->refs--); }
static void rt_fatal(const char *message) { fputs(message, stderr); abort(); }
static int deferred = 1;
static unsigned dropped;
static int vk_texture_deferred(void) { return deferred; }
static void vk_texture_lock(void) {}
static void vk_texture_unlock(void) {}
static void vk_cpu_sample_release_locked(VkCpuSampleRead *read) { assert(read->uses--); dropped++; }
static void cpu_sample_draw_release(DrawCtx *draw) {
    for (uint32_t i = 0; i < draw->cpu_sample_count; i++) vk_cpu_sample_release_locked(&draw->cpu_samples[i].read);
    draw->cpu_sample_count = 0;
    draw->cpu_sample_retry = 0;
}

static struct {
    VkImage image[VK_POOL_TEX * VK_POOL_KINDS];
    VkImageView view[VK_POOL_TEX * VK_POOL_KINDS];
} PL;

#include "publication_parts.inc"

int main(void) {
    const uint32_t low = 3, delayed = 19, high = 32760, kind = 2;
    const uint32_t high_entry = kind * VK_POOL_TEX + high;
    VkNativeImageHold first = {1}, old_high = {1}, replacement = {1};
    VkTextureTableCut old = 1, later = 2;
    DrawCtx draw = {0};
    VkExec ex = {.dc = &draw};
    named_table.installed = 1;
    named_table.live = 2;
    named_table.cut = &old;
    named_table.sequence = named_table.set_sequence[1] = 11;
    named_table.registrations[high] = 77;
    named_table.registrations[low] = 76;
    named_table.holds[high_entry] = &old_high;
    PL.image[high_entry] = 800;
    PL.view[high_entry] = 804;
    named_table_dirty(low, NULL);
    named_table_dirty(delayed, NULL);
    TextureTableRefresh refresh = {.cut = &old, .position = {2, 14}, .count = 2, .kinds = 1u << kind};
    refresh.cells = calloc(2, sizeof *refresh.cells);
    assert(refresh.cells);
    refresh.cells[0] = (TextureTableCell){.id = low, .registration = 90, .resolved_view = 1};
    refresh.cells[0].views[kind] = (TextureTableView){702, 707, &first};
    refresh.cells[1].id = delayed;

    named_table_compare(&refresh);
    assert(refresh.changed && !named_table_matches(1, &refresh));
    assert(!named_table_resolve_pending(&ex, &refresh));
    assert(refresh.failure == VK_TEXTURE_SAMPLE_DEFERRED && resolved == 1);
    named_table_retry_save(&ex, &refresh);
    assert(refresh.failure == VK_TEXTURE_SAMPLE_DEFERRED && !refresh.cut && draw.table_retry->count == 3);
    assert(first.refs == 1 && old_high.refs == 2 && draw.table_retry->position.ordinal == 14);
    draw.cpu_samples[0].read = (VkCpuSampleRead){.uses = 1};
    draw.cpu_samples[1].read = (VkCpuSampleRead){.astc_policy = 1, .uses = 1};
    draw.cpu_sample_count = 2;
    cpu_sample_draw_end_attempt(&draw);
    assert(draw.cpu_sample_retry && draw.cpu_sample_count == 2 && dropped == 0);

    named_table.cut = &later;
    named_table.holds[high_entry] = &replacement;
    PL.image[high_entry] = 900;
    PL.view[high_entry] = 904;
    vk_native_image_release(&old_high);
    assert(named_table_resolve_pending(&ex, draw.table_retry));
    assert(resolved == 2 && draw.table_retry->replay && draw.table_retry->cut == &old);
    assert(draw.table_retry->cells[0].views[kind].image == 702);
    assert(draw.table_retry->cells[2].id == high && draw.table_retry->cells[2].views[kind].view == 804);
    assert(draw.table_retry->cells[2].views[kind].native == &old_high && old_high.refs == 1);
    for (uint32_t i = 0; i < draw.table_retry->count; i++) named_table_release_cell(&draw.table_retry->cells[i]);
    free(draw.table_retry->cells);
    free(draw.table_retry);
    draw.table_retry = NULL;
    assert(first.refs == 0 && old_high.refs == 0 && replacement.refs == 1);
    cpu_sample_draw_end_attempt(&draw);
    assert(draw.cpu_sample_retry && draw.cpu_sample_count == 1 && dropped == 1);
    deferred = 0;
    cpu_sample_draw_end_attempt(&draw);
    assert(!draw.cpu_sample_retry && !draw.cpu_sample_count && dropped == 2);

    TextureTableRefresh same = {.cut = &later, .kinds = 1u << kind};
    named_table_compare(&same);
    assert(named_table_matches(1, &same));
    puts("texture table projection: low/high views and acquired direct reads survive same-operation replay");
    // Model the retained table after a cold registration burst. Eligibility follows the production
    // retry ledger: spent frames leave existing defaults alone; a new frame revisits scarce providers.
    memset(named_table.dirty, 0, sizeof named_table.dirty);
    for (uint32_t id = 40; id < 2040; id++) named_table_retry_cell(id, VK_TEXTURE_TABLE_BUDGET);
    named_table_retry_cell(high, VK_TEXTURE_TABLE_NATIVE_MISSING);
    named_table.sampled_retry_frame = 12;
    TextureTableRefresh pressure = {.frame = 12, .creation_budget = 0};
    named_table_schedule_pending(&pressure);
    assert(!named_table.dirty[1] && !named_table.dirty[high / 64]);
    pressure.creation_budget = 16;
    named_table_schedule_pending(&pressure);
    assert(named_table.dirty[1] == UINT64_MAX && !named_table.dirty[high / 64]);
    pressure.frame++;
    named_table_schedule_pending(&pressure);
    assert(named_table.dirty[high / 64] & (UINT64_C(1) << (high % 64)));
    named_table_retry_cell(40, 0);
    named_table_retry_cell(41, VK_TEXTURE_TABLE_MISSING_VIEW);
    assert(named_table.backlog == 1998 && named_table.retries == 2000);
    assert(!(named_table.pending[0] & (UINT64_C(1) << 40)));
    puts("texture table cold backlog: 2001 captured registrations respect creation window and sparse retries");
    return 0;
}
