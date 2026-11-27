#include <assert.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "vk_exec_span_trace.h"

typedef struct { unsigned op, size; } op_hdr;
typedef struct { const uint8_t *cur, *seg; } cmd_t;
typedef struct { uint64_t made_at; } copy_prefix;
static copy_prefix copied;
static unsigned long long clock_ticks;
static unsigned reports;
static int copy_lock, copy_indexed;
static uint64_t kern_now_ns(void) { return ++clock_ticks; }
static void plat_mutex_lock_shared(int *lock) { assert(!(*lock)++); }
static void plat_mutex_unlock_shared(int *lock) { assert((*lock)-- == 1); }
static copy_prefix *nvn_hm_get(int *map, const uint64_t *handle) {
    assert(map == &copy_indexed && copy_lock == 1);
    return *handle == 1 ? &copied : NULL;
}
static void rt_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void rt_log(const char *format, ...) {
    char row[2048];
    va_list args;
    va_start(args, format);
    assert(vsnprintf(row, sizeof row, format, args) < (int)sizeof row);
    va_end(args);
    assert(strstr(row, "exec-span frame=10 level="));
    assert(strstr(row, "content_checked="));
    puts(row);
    reports++;
}

#include "nvn_exec_span_origins.inc"
#include "vk_exec_span_trace.inc"

typedef struct { op_hdr h; uint64_t payload; } DrawRecord;

static void sample(DrawRecord *record, uint64_t gen, unsigned level, uint64_t change, uint32_t missing) {
    SpanShape shape = span_capture((uint8_t *)record, sizeof *record, gen, level);
    assert(shape.visit);
    span_draw = (SpanDraw){.start = kern_now_ns(), .declared = 3, .active = 1};
    span_observe(&span_draw.level[level], shape, 0, level);
    for (unsigned field = 0; field < SPAN_PARTS; field++) {
        if (missing & (1u << field)) continue;
        uint64_t v[2] = {field, (change & (1u << field)) != 0};
        vk_exec_span_trace_piece(field, v, sizeof v);
    }
    vk_exec_span_trace_issued();
    span_finish();
}
int main(void) {
    VkRenderingAttachmentInfo color = {.imageView = (VkImageView)3, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    VkRenderingInfo pass = {.colorAttachmentCount = 1, .pColorAttachments = &color};
    span_pass(1, &pass);
    uint64_t target = span_target.key;
    color.imageView = (VkImageView)4;
    span_pass(1, &pass);
    assert(target != span_target.key);
    SpanDraw saved = {.active = 1};
    span_resume(&saved);
    assert(vk_exec_span_trace_observing());
    span_draw.active = 0;
    DrawRecord cmd = {{12, sizeof cmd}, 7};
    cmd_t recorder = {.cur = (uint8_t *)&cmd + 8, .seg = (uint8_t *)&cmd};
    copy_prefix child = {41};
    span_find_recording(&recorder, 1);
    span_note_recording(&recorder, &child, 8);
    copied.made_at = 3;
    span_publish_recording(&recorder, copied.made_at);
    ExecSpanOrigins origins = nvn_exec_span_origins(1);
    assert(origins.generation == 3 && origins.count == 1);
    assert(origins.child[0].generation == 41 && origins.child[0].begin == 8 && origins.child[0].end == 16);
    assert(!nvn_exec_span_origins(2).generation);
    span_publish_recording(&recorder, 3 + SPAN_ORIGIN_SLOTS);
    assert(nvn_exec_span_origins(1).incomplete && nvn_exec_span_origins(1).generation == 3);

    span_bytes = calloc(SPAN_CAPTURE_COUNT, sizeof *span_bytes);
    span_closure = calloc(SPAN_CLOSURE_COUNT, sizeof *span_closure);
    span_budget[0] = span_budget[1] = 1024 * 1024;
    sample(&cmd, 3, 0, 0, 0);
    sample(&cmd, 3, 0, 0, 0);
    assert(span_totals[0].observed_equal == 1 && span_totals[0].same_generation == 1);
    cmd.payload++;
    sample(&cmd, 4, 0, (1u << SPAN_OFFSET) | (1u << SPAN_DYNAMIC), 0);
    assert(span_totals[0].shapes == 2 && span_totals[0].checked_content == 2 && span_totals[0].content == 1);
    assert(span_totals[0].offset_changes == 1 && span_totals[0].dynamic_changes == 1);
    assert(span_totals[0].dynamic_only == 1 && span_totals[0].reason[SPAN_OFFSET] == 1);
    sample(&cmd, 4, 0, 1u << SPAN_DESCRIPTOR, 0);
    assert(span_totals[0].reason[SPAN_DESCRIPTOR] == 1);
    sample(&cmd, 4, 0, 0, 1u << SPAN_AUTHORITY);
    assert(span_totals[0].reason[SPAN_MISSING] == 1 && span_totals[0].comparisons == 4);
    assert(span_totals[0].renewable == 2 && span_totals[0].covered_decl_ns == 6);
    sample(&cmd, 41, 1, 0, 0);
    sample(&cmd, 41, 1, 1u << SPAN_OWNER, 0);
    assert(span_totals[1].reason[SPAN_OWNER] == 1 && span_totals[1].renewable == 1);
    span_budget[1] = 0;
    assert(!span_capture((uint8_t *)&cmd, sizeof cmd, 41, 1).visit);
    assert(span_totals[0].seen == 5 && span_totals[1].seen == 2);
    span_frame = 9;
    span_report(10, 4000000, 0);
    span_report(10, 4000000, 0);
    assert(reports == 2);
    free(span_bytes);
    free(span_closure);
    free(span_origins);
}
