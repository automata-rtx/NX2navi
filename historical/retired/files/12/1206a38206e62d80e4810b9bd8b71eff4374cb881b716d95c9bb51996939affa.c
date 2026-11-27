#include <assert.h>
#include <string.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#define rc_registry_runtime fixture_null_runtime
#include "resource_core_registry.c"
#undef rc_registry_runtime
#include "vk_exec.h"
#include "texture_resource.h"
#include "vk_cpu_sample.h"
#include "resource_texture_source.h"

typedef struct { uint32_t serial; } CbRes;
struct DrawCtx { CbRes *res; };
typedef struct {
    const CbRes *owner;
    uint64_t fence;
    VkUsnapLease lease;
    VkDescriptorBufferInfo descriptor;
} MixedUniformBinding;

static uint64_t capture = 1;
static unsigned snapshot_resolutions;
static int snapshot_live = 1;

int vk_usnap_lease_valid(const VkUsnapLease *lease) {
    return snapshot_live && lease->capture == capture;
}

int vk_usnap_find_lease(uint64_t address, uint64_t bytes, uint64_t align, VkDescriptorBufferInfo *out, VkUsnapLease *lease) {
    snapshot_resolutions++;
    *lease = (VkUsnapLease){0};
    if (!snapshot_live || address % align) return 0;
    *out = (VkDescriptorBufferInfo){(VkBuffer)(uintptr_t)(100 + capture), address, bytes};
    *lease = (VkUsnapLease){capture, address, bytes, align, 0, 0};
    return 1;
}

typedef struct { int unused; } MaterialSource;
typedef struct {
    struct { void *instance; VkImage image; } resident;
} FixtureMaterial;
typedef struct {
    FixtureMaterial *material;
    VkTexImage pub;
    int uploaded, up_retry, source_blocked;
    RcRegistrySource source_registration;
    RcRegistryHandle source_handle;
    RcRegistryReadObservation source_read_permission;
    TextureSourceStamp source_stamp, source_authority_stamp;
    TextureSourceAuthority source_authority, source_committed_authority;
    const TextureSourceSpan *source_spans;
    uint32_t source_count;
} Tex;

static RcRegistry *registry;
static RcRegistryReadObservation original;
static uint64_t submit_epoch = 3;
static unsigned byte_observations;
static int bytes_clean = 1, current_command_reads = 1;
static RcRegistryPosition current_position;

static int content_image_eligible(const Tex *entry) { return entry->pub.image != VK_NULL_HANDLE; }
RcRegistry *rc_registry_runtime(void) { return registry; }
RcRegistryPosition vk_exec_resource_position(void) { return current_position; }
int vk_exec_effects_read_allowed(uint64_t address, uint64_t bytes) {
    assert(address == original.range.offset && bytes == original.range.size);
    return current_command_reads;
}
int vk_mem_observe_subresources(uint64_t address, uint64_t bytes, const TextureSourceStamp *stamp,
    uint32_t epoch, const TextureSourceSpan *spans, uint32_t count, TextureSourceObservation *out) {
    assert(address == original.range.offset && bytes == original.range.size && epoch == submit_epoch && spans && count);
    byte_observations++;
    out->stamp = *stamp;
    return bytes_clean ? TEX_SOURCE_CLEAN : TEX_SOURCE_UNKNOWN;
}
static struct { unsigned observed; } resource_bridge;
#include "under-test.inc"

int main(void) {
    CbRes owner = {1}, new_owner = {2};
    struct DrawCtx context = {.res = &owner};
    VkExec ex = {.dc = &context, .fence = 1};
    VkUsnapLease lease;
    VkDescriptorBufferInfo uniform;
    MixedUniformBinding binding = {0};
    assert(mixed_uniform_descriptor(&ex, &binding, 0x1000, 128, 32, &uniform, &lease));
    assert(snapshot_resolutions == 1);

    registry = rc_registry_create((RcRegistryConfig){64, 32, 4});
    assert(registry);
    const RcSourceRange range = {1, 0x5000, 128};
    const TextureSourceSpan span = {0, range.size};
    Tex entry = {.uploaded = 1, .source_count = 1, .source_spans = &span};
    assert(rc_registry_source_acquire(registry, 123, range, &entry.source_registration) == RC_REGISTRY_OK);
    entry.source_handle = entry.source_registration.handle;
    entry.source_stamp = (TextureSourceStamp){.mapping = 1, .protection = 1, .lineage = 1, .generation = 1};
    FixtureMaterial material = {.resident = {&entry, (VkImage)(uintptr_t)111}};
    entry.material = &material;
    entry.pub.image = material.resident.image;
    VkCpuSampleRead read = {.source = entry.source_registration, .position = {1, 2},
        .address = range.offset, .size = range.size};
    current_position = read.position;
    assert(rc_registry_declare_through(registry, read.position) == RC_REGISTRY_OK);
    assert(rc_registry_observe_at(registry, entry.source_handle, submit_epoch, read.position, &original) == RC_REGISTRY_OK);
    entry.source_read_permission = original;
    entry.source_committed_authority.ordered = original;
    TextureSourceObservation observation = {0};
    assert(cpu_sample_resident_observe(&entry, &(MaterialSource){0}, &read, &observation));
    assert(resource_bridge.observed == 1 && byte_observations == 1);
    assert(entry.source_authority.ordered.handle.id == original.handle.id);

    read.position.ordinal = 6;
    current_position = read.position;
    RcRegistryWrite unrelated;
    assert(rc_registry_write_begin_at(registry, (RcSourceRange){1, 0x9000, 16}, RC_REGISTRY_BUFFER,
        (RcRegistryPosition){1, 3}, &unrelated) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry, read.position) == RC_REGISTRY_OK);
    assert(mixed_uniform_descriptor(&ex, &binding, 0x1000, 128, 32, &uniform, &lease));
    assert(snapshot_resolutions == 1);
    assert(cpu_sample_resident_observe(&entry, &(MaterialSource){0}, &read, &observation));
    assert(entry.source_authority.ordered.position.ordinal == 6);
    RcRegistryReadObservation ordered;
    assert(rc_registry_observe_at(registry, entry.source_handle, submit_epoch, read.position, &ordered) == RC_REGISTRY_OK);
    TextureSourceAuthority reference = {.ordered = ordered};
    assert(texture_authority_same(&reference, &entry.source_authority));
    bytes_clean = 0;
    assert(!cpu_sample_resident_observe(&entry, &(MaterialSource){0}, &read, &observation));
    bytes_clean = 1;
    current_command_reads = 0;
    assert(!cpu_sample_resident_observe(&entry, &(MaterialSource){0}, &read, &observation));
    current_command_reads = 1;
    read.exact_block = 1;
    assert(!cpu_sample_resident_observe(&entry, &(MaterialSource){0}, &read, &observation));
    read.exact_block = 0;
    RcRegistryWrite overlapping;
    read.position.ordinal = 10;
    current_position = read.position;
    assert(rc_registry_write_begin_at(registry, range, RC_REGISTRY_IMAGE, (RcRegistryPosition){1, 9}, &overlapping) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry, read.position) == RC_REGISTRY_OK);
    assert(!cpu_sample_resident_observe(&entry, &(MaterialSource){0}, &read, &observation));
    assert(resource_bridge.observed == 2 && entry.source_authority.ordered.position.ordinal == 6);

    context.res = &new_owner;
    assert(mixed_uniform_descriptor(&ex, &binding, 0x1000, 128, 32, &uniform, &lease) && snapshot_resolutions == 2);
    capture++;
    assert(mixed_uniform_descriptor(&ex, &binding, 0x1000, 128, 32, &uniform, &lease) && snapshot_resolutions == 3);
    assert((uintptr_t)uniform.buffer == 102);
    snapshot_live = 0;
    assert(!mixed_uniform_descriptor(&ex, &binding, 0x1000, 128, 32, &uniform, &lease) && !binding.owner);
    assert(rc_registry_write_cancel(registry, unrelated) == RC_REGISTRY_OK);
    assert(rc_registry_write_cancel(registry, overlapping) == RC_REGISTRY_OK);
    assert(rc_registry_source_release(registry, &entry.source_registration) == RC_REGISTRY_OK);
    rc_registry_destroy(registry);
    return 0;
}
