// Runtime-only uniform-load variants. The shader cache and guest arithmetic remain unchanged.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define VK_DRAW_RECORD_MAX_BINDINGS 64
#define VK_DRAW_RECORD_MAX_TARGETS 1024
#define VK_DRAW_RECORD_HEADER_BYTES 16u
#define VK_DRAW_RECORD_ROW_BYTES 16u

typedef struct { uint64_t zero_address, reserved; } VkDrawRecordHeader;
typedef struct { uint64_t address; uint32_t range, reserved; } VkDrawRecordRow;
typedef struct { uint64_t vertex, fragment; } VkDrawRecordPush;

enum {
    VK_DR_OK, VK_DR_LAYOUT, VK_DR_DYNAMIC_INDEX, VK_DR_LOAD_TYPE, VK_DR_POINTER_USE,
    VK_DR_DECORATION, VK_DR_NO_LOAD, VK_DR_REASON_COUNT
};
typedef struct {
    uint32_t set, binding, row;
    uint32_t load_count, max_byte_end, reason;
} VkDrawRecordBinding;
typedef struct {
    uint32_t stage;                 // SPIR-V execution model: 0 vertex, 4 fragment
    uint32_t n_bindings;
    VkDrawRecordBinding bindings[VK_DRAW_RECORD_MAX_BINDINGS];
} VkDrawRecordAnalysis;

const char *vk_draw_record_reason(uint32_t reason);
// Parse 1..VK_DRAW_RECORD_MAX_TARGETS distinct input IDs, each exactly 64 lowercase hex characters, comma-separated.
// Whitespace, empty IDs and duplicates are invalid. Returns the count, or 0 on invalid/NULL input; failure leaves
// targets unchanged.
int vk_draw_record_targets_parse(const char *text, uint8_t targets[VK_DRAW_RECORD_MAX_TARGETS][32]);
// Inspect direct, constant-index Uniform Block loads. Unsupported banks are reported individually; malformed modules,
// existing push constants, unsupported execution models or addressing models reject the whole module. No Vulkan calls.
int vk_draw_record_analyze(const uint32_t *words, uint64_t count, VkDrawRecordAnalysis *out, char *err, size_t cap);
// Convert only selected set/binding pairs, using their caller-assigned row indices. push_offset is 0 for vertex and 8
// for fragment. Returns malloc-owned words, or NULL with err filled. Requires bufferDeviceAddress and shaderInt64.
// The caller supplies a live, 8-byte-aligned record/header and a valid aligned zero word until GPU completion. Rows
// contain 4-byte-aligned addresses and exact descriptor ranges. Initial equivalence runs must additionally require
// each selected binding's max_byte_end <= its resolved descriptor range: ordinary robust-buffer OOB values can vary.
// Each generated physical read checks its range and address overflow before selecting the real or zero-word pointer.
uint32_t *vk_draw_record_transform(const uint32_t *words, uint64_t count,
                                   const VkDrawRecordBinding *selected, uint32_t n_selected, uint32_t push_offset,
                                   uint64_t *out_count, char *err, size_t cap);
