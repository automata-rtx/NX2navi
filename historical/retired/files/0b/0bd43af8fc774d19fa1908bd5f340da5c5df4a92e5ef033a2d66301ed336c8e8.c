#include <assert.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "vk_exec_span_trace.h"

typedef struct { uint32_t op, size; } op_hdr;
enum { OP_DRAW = 1, OP_DRAW_IDX, OP_BIND_UBO, OP_BIND_SSBO, OP_BIND_VBUF };
typedef struct { int32_t prim, first, count, base_instance, instances; } p_draw;
typedef struct { int32_t prim, itype, count, base_vertex, base_instance, instances; uint64_t ibuf; } p_draw_idx;
typedef struct { int32_t stage, index; uint64_t addr, size; } p_bind_buf;
typedef struct { uint64_t address, size; } NVNbufferRange;
typedef struct { int32_t first, n; NVNbufferRange r[16]; } p_bind_vbuf;
typedef struct { size_t begin, end; } NvnRecordSpan;
typedef struct { const uint8_t *commands; size_t bytes; const NvnRecordSpan *spans; size_t nspans; } NvnRecordPlan;
typedef struct { const uint8_t *cur, *seg; } cmd_t;
typedef struct { uint64_t made_at; } copy_prefix;
static copy_prefix copied;
static uint64_t clock_ticks;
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
    puts(row);
    reports++;
}

#include "nvn_exec_span_origins.inc"
#include "vk_exec_span_trace.inc"

typedef struct { op_hdr h; p_bind_buf uniform; op_hdr then; p_draw_idx draw; } DrawPair;

static void sample(SpanShape shape, unsigned level, uint64_t changed, unsigned hole, unsigned empty) {
    assert(shape.visit);
    span_draw = (SpanDraw){.start = kern_now_ns(), .declared = 3, .active = 1};
    span_observe(&span_draw.level[level], shape, 0, level);
    for (unsigned field = 0; field < SPAN_PARTS; field++) {
        unsigned mask = 1u << field;
        if (hole & mask) continue;
        if (empty & mask) {
            vk_exec_span_trace_empty(field);
            continue;
        }
        uint64_t v[] = {field, (changed & mask) != 0};
        vk_exec_span_trace_piece(field, v, sizeof v);
    }
    if (hole & (1u << SPAN_AUTHORITY)) vk_exec_span_trace_decl_missing(SPAN_DECL_OPAQUE);
    vk_exec_span_trace_issued();
    span_finish();
}

int main(void) {
    const uint32_t n = 20000;
    DrawPair *records = calloc(n, sizeof *records);
    span_closure = calloc(SPAN_CLOSURE_COUNT, sizeof *span_closure);
    assert(records && span_closure);
    const size_t bytes = n * sizeof *records;
    assert(bytes > 2 * SPAN_LARGE_BYTES);
    for (uint32_t i = 0; i < n; i++) {
        records[i] = (DrawPair){.h={OP_BIND_UBO, sizeof(op_hdr) + sizeof(p_bind_buf)},
            .uniform={1, 1, 0x20000000 + (uint64_t)i * 256, 256},
            .then={OP_DRAW_IDX, sizeof(op_hdr) + sizeof(p_draw_idx)}, .draw={3, 1, 24, 0, 0, 1, 0x30000000}};
    }
    const NvnRecordSpan compiler_spans[] = {{0, 3 * sizeof *records}, {3 * sizeof *records, bytes}};
    const NvnRecordPlan plan = {(uint8_t *)records, bytes, compiler_spans, 2};
    SpanShape parent_a = span_capture(&plan, 0, bytes, 31);
    SpanShape child_a = span_capture(&plan, sizeof *records, bytes - sizeof *records, 41);
    assert(parent_a.visit && child_a.visit && child_a.bytes > SPAN_LARGE_BYTES);
    SpanShape parent_b = span_capture(&plan, 0, bytes, 31);
    assert(parent_b.literal == parent_a.literal && parent_b.visit != parent_a.visit);
    records[n - 2].uniform.addr += 256;
    records[n - 2].draw.count++;
    SpanShape parent_c = span_capture(&plan, 0, bytes, 32);
    SpanShape child_b = span_capture(&plan, sizeof *records, bytes - sizeof *records, 42);
    assert(parent_c.shape == parent_a.shape && parent_c.normalized == parent_a.normalized);
    assert(child_b.shape == child_a.shape && child_b.normalized == child_a.normalized);
    assert(parent_c.literal != parent_a.literal && child_b.literal != child_a.literal);
    assert(child_b.arguments != child_a.arguments && child_b.bindings != child_a.bindings);
    struct { op_hdr h; int32_t first, n; NVNbufferRange range; } vertex = {
        {OP_BIND_VBUF, sizeof vertex}, 1, 1, {123, 500}};
    const NvnRecordPlan vertex_only = {(uint8_t *)&vertex, sizeof vertex, NULL, 0};
    SpanShape vertex_a = span_capture(&vertex_only, 0, sizeof vertex, 4);
    vertex.range.address++;
    SpanShape vertex_b = span_capture(&vertex_only, 0, sizeof vertex, 5);
    assert(vertex_a.visit && vertex_b.visit && vertex_a.bindings != vertex_b.bindings);
    assert(vertex_a.shape == vertex_b.shape && vertex_a.normalized == vertex_b.normalized);
    vertex.n = 2;
    assert(!span_capture(&vertex_only, 0, sizeof vertex, 6).visit);
    assert(!span_capture(&plan, 1, bytes, 32).visit);
    const NvnRecordSpan gap[] = {{0, sizeof *records}, {2 * sizeof *records, bytes}};
    NvnRecordPlan invalid = plan;
    invalid.spans = gap;
    assert(!span_capture(&invalid, 0, bytes, 32).visit);

    cmd_t recorder = {.cur = (uint8_t *)records + sizeof *records, .seg = (uint8_t *)records};
    copy_prefix child = {41};
    span_find_recording(&recorder, 1);
    span_note_recording(&recorder, &child, child_a.bytes);
    copied.made_at = 31;
    span_publish_recording(&recorder, copied.made_at);
    ExecSpanOrigins origins = nvn_exec_span_origins(1);
    assert(origins.count == 1 && origins.child[0].generation == 41);
    assert(origins.child[0].end - origins.child[0].begin == child_a.bytes);

    VkRenderingAttachmentInfo color = {.imageView = (VkImageView)3, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    VkRenderingInfo pass = {.colorAttachmentCount = 1, .pColorAttachments = &color};
    span_pass(1, &pass);
    assert(span_target.cb == 1);
    SpanDraw saved = {.active = 1};
    span_resume(&saved);
    assert(vk_exec_span_trace_observing());
    span_draw.active = 0;

    span_frame = 9;
    span_report(10, 5100000, 0);   // Empty startup coverage must fail acceptance.

    unsigned empty = (1u << SPAN_DESCRIPTOR) | (1u << SPAN_DESCRIPTOR_OFFSET) | (1u << SPAN_TABLE) | (1u << SPAN_TABLE_OFFSET);
    sample(parent_a, 0, 0, 0, empty);
    sample(parent_b, 0, 0, 0, empty);
    sample(parent_c, 0, (1u << SPAN_VERTEX_OFFSET) | (1u << SPAN_DYNAMIC), 0, empty);
    assert(span_totals[0].same_generation == 1 && span_totals[0].normalized_equal == 2);
    assert(span_totals[0].literal_equal == 1 && span_totals[0].patch_only == 1 && span_totals[0].complete == 2);
    assert(span_totals[0].known_empty[SPAN_DESCRIPTOR] == 2 && span_totals[0].unknown[SPAN_DESCRIPTOR] == 0);
    assert(span_totals[0].changed[SPAN_VERTEX_OFFSET] == 1 && span_totals[0].changed[SPAN_DYNAMIC] == 1);
    sample(child_a, 1, 0, 0, 0);
    sample(child_b, 1, 1u << SPAN_PART, (1u << SPAN_AUTHORITY) | (1u << SPAN_DESCRIPTOR), 0);
    assert(span_totals[1].complete == 0);
    assert(span_totals[1].comparisons == 1 && span_totals[1].declaration_missing[SPAN_DECL_OPAQUE] == 1);
    assert(span_totals[1].unknown[SPAN_DESCRIPTOR] == 1 && span_totals[1].known_empty[SPAN_DESCRIPTOR] == 0);
    assert(span_totals[1].changed[SPAN_PART] == 1 && span_totals[1].command_arguments_changed == 1);

    span_parents = 3;
    span_large_parents = 3;
    span_large_observed = parent_a.visit != 0;
    span_large_observed += (parent_b.visit != 0) + (parent_c.visit != 0);
    span_draw_candidates = span_parent_selected = 3;
    span_child_selected = 2;
    span_report(20, 8200000, 0);
    assert(reports == 6);

    free(records);
    free(span_closure);
    free(span_origins);
}
