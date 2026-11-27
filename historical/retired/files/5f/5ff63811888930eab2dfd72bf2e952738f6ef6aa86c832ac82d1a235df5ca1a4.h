// The device address table (vk_gpa.c): GPU address pages to buffer device addresses for shaders' global memory accesses.
#pragma once
#include <stdint.h>

#include "vk.h"
#include "vk_regular_buffer.h"
#include "resource_core_registry.h"

#define VK_GPA_CB_SLOT 0x40   // res.json cb_slot of the table (translator ResourceManager.DeviceAddressTableCbSlot)
typedef struct {
    void *owner;
    VkRegularBufferStorage kind;
    VkDeviceMemory memory;
    uint64_t offset, size;
    int external;
} VkGpaSourceOwner;
typedef struct {
    VkDeviceMemory memory;
    uint64_t offset, size;
    int external;
} VkGpaNativeRange;
typedef struct VkGpaNativeFootprint VkGpaNativeFootprint;
typedef enum {
    VK_GPA_FOOTPRINT_UNPROVED,
    VK_GPA_FOOTPRINT_DISJOINT,
    VK_GPA_FOOTPRINT_OVERLAP
} VkGpaFootprintRelation;
typedef struct VkGpaBinding VkGpaBinding;
typedef struct VkGpaWriteScope VkGpaWriteScope;

int vk_gpa_wanted(void);                   // the device has buffer device addresses and NX2NAVI_GPA is not 0
int vk_gpa_wanted_ctx(const VkCtx *c);     // the same during device creation, before vk_ctx() returns it
int vk_gpa_on(void);                       // the table exists (created on first use)
uint64_t vk_gpa_device_address(VkBuffer b);
VkDescriptorBufferInfo vk_gpa_info(void);  // the compatibility table
// Select the exact current table generation while the pool registry excludes remap and mirror eviction.
VkGpaBinding *vk_gpa_bind_locked(VkGpaWriteScope *, RcRegistryPosition, VkDescriptorBufferInfo *, uint64_t *);
VkGpaBinding *vk_mem_gpa_binding(VkGpaWriteScope *, RcRegistryPosition, uint64_t topology, VkDescriptorBufferInfo *,
                                uint64_t *);
void vk_gpa_binding_retain(VkGpaBinding *);
void vk_gpa_binding_release(VkGpaBinding *);
void vk_gpa_binding_confirm(VkGpaWriteScope *, VkGpaBinding *);
// A footprint is available only after the actual dispatch adopts its selected table generation.
const VkGpaNativeFootprint *vk_gpa_write_footprint(const VkGpaWriteScope *);
// The selected span is already held for this actual Vulkan command.
int vk_mem_physical_buffer_write(const VkMemSpan *, uint64_t bytes, VkGpaNativeRange *);
const VkGpaNativeFootprint *vk_gpa_footprint_from_buffer(VkGpaNativeRange);
// The caller bounds the original writable range with the actual packed descriptor or shader proof.
int vk_mem_physical_shader_buffer_write(const VkMemSpan *, uint64_t bytes, VkGpaNativeRange [2], uint32_t *count);
int vk_native_physical_image_write(VkImage, VkGpaNativeRange *);
const VkGpaNativeFootprint *vk_gpa_footprint_union(const VkGpaNativeFootprint *,
    const VkGpaNativeRange *, uint32_t count);
void vk_gpa_footprint_retain(const VkGpaNativeFootprint *);
void vk_gpa_footprint_release(const VkGpaNativeFootprint *);
uint32_t vk_gpa_footprint_count(const VkGpaNativeFootprint *);
int vk_gpa_footprint_range(const VkGpaNativeFootprint *, uint32_t, VkGpaNativeRange *);
VkGpaFootprintRelation vk_gpa_footprint_query(const VkGpaNativeFootprint *, VkDeviceMemory, uint64_t offset,
                                             uint64_t bytes, int independent_device_allocation);
// Maps the pages [lo, hi) holds whole to buf, whose byte 0 is GPU address buf_lo. Returns the record (0: not mapped).
uint32_t vk_gpa_map(uint64_t lo, uint64_t hi, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence, VkGpaSourceOwner);
// Virtual mappings may reach CPU-visible physical storage at a different address; both ranges share writer exclusion.
uint32_t vk_gpa_map_alias(uint64_t lo, uint64_t hi, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence,
                          uint64_t canonical_lo, uint64_t canonical_hi, VkGpaSourceOwner);
// Unmaps the pages of [lo, hi) that name rec; cover (may be NULL) gives the record of another live buffer that holds a
// page whole, or 0. rec is reused once the GPU finished the submissions issued until now.
void vk_gpa_unmap(uint64_t lo, uint64_t hi, uint32_t rec, uint32_t (*cover)(uint64_t page_addr));
// Unmaps every page of [lo, hi), whatever record it names (pages of a virtual pool whose physical memory goes away).
void vk_gpa_clear(uint64_t lo, uint64_t hi);
// Moves the pages of [lo, hi) that name old_rec (or none) to buf (a pool's VRAM mirror), with old_rec's buffer as their
// twin, which shaders write too; returns the new record.
uint32_t vk_gpa_remap(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence, VkGpaSourceOwner);
// The same without the twin: the pages name buf alone (a pool whose VRAM mirror is evicted goes back to its imported
// buffer).
uint32_t vk_gpa_remap_plain(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo, int cpu_visible_after_fence, VkGpaSourceOwner);
// A physical-store command captures all reachable mappings. Additions to the mutable table join every live scope
// before their page entries become visible. End only at command cancellation or actual submission completion.
typedef struct { uint64_t addr, size; } VkGpaEffectRange;
VkGpaWriteScope *vk_gpa_write_begin(void);
VkGpaWriteScope *vk_gpa_write_begin_at(const VkGpaEffectRange *ranges, uint32_t count, int complete, RcRegistryPosition position);
// Complete proven guest-address effects, not descriptor extents. Mapping additions retain only their intersection
// and its canonical alias. Invalid/unproved ranges must use the whole-domain entry above.
VkGpaWriteScope *vk_gpa_write_begin_ranges(const VkGpaEffectRange *ranges, uint32_t count);
void vk_gpa_write_cancel(VkGpaWriteScope *scope);
void vk_gpa_write_abandon(VkGpaWriteScope *scope, int may_have_executed);
void vk_gpa_write_complete(VkGpaWriteScope *scope, uint64_t fence);
void vk_gpa_report(void);
void vk_gpa_effects_report(uint64_t frame);
void vk_gpa_shutdown(void);
