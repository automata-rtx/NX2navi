#pragma once

#include <stddef.h>
#include <stdint.h>

enum { SPAN_CHILD_MAX = 16 };

typedef struct {
    uint64_t generation;
    size_t begin, end;
} ExecSpanOrigin;

typedef struct {
    uint64_t generation;
    unsigned count, incomplete;
    ExecSpanOrigin child[SPAN_CHILD_MAX];
} ExecSpanOrigins;

enum {
    SPAN_PIPELINE, SPAN_TARGET, SPAN_DESCRIPTOR, SPAN_TABLE, SPAN_VERTEX, SPAN_INDEX, SPAN_AUTHORITY,
    SPAN_OWNER, SPAN_PART, SPAN_DESCRIPTOR_OFFSET, SPAN_TABLE_OFFSET, SPAN_VERTEX_OFFSET, SPAN_INDEX_OFFSET,
    SPAN_DYNAMIC, SPAN_PARTS
};

enum {
    SPAN_DECL_NO_RECEIPT, SPAN_DECL_CONDITIONAL, SPAN_DECL_UNBOUNDED,
    SPAN_DECL_OPAQUE, SPAN_DECL_GPA, SPAN_DECL_IMAGE, SPAN_DECL_REASONS
};

int vk_exec_span_trace_enabled(void);
ExecSpanOrigins nvn_exec_span_origins(uint64_t handle);
int vk_exec_span_trace_observing(void);
int vk_exec_span_trace_has(unsigned field);
void vk_exec_span_trace_piece(unsigned field, const void *bytes, size_t size);
void vk_exec_span_trace_empty(unsigned field);
void vk_exec_span_trace_decl_missing(unsigned reason);
void vk_exec_span_trace_target(uintptr_t cb);
void vk_exec_span_trace_issued(void);
