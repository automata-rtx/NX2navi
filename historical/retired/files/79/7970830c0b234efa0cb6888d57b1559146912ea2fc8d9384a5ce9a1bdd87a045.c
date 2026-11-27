#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t VkImage, VkImageView, VkBuffer;
#define VK_NULL_HANDLE 0
typedef void *VmaAllocation;
typedef struct { uint32_t format, width, height; } ImgKey;
typedef struct { uint64_t base, size; } RtRange;
typedef struct { RtRange heap, alias; } RtGuestLayout;
typedef struct { VkBuffer buffer; uint64_t offset; void *pool; VmaAllocation alloc; } VkMemSpan;
typedef struct { VkImage image; } VkTextureSample;
typedef int VkTextureSampleStatus;
typedef struct { int target, format, flags, samples; uint32_t width, height, depth, levels; } nvn_texdesc;
typedef struct {
    uint8_t *mem;
    struct { uint64_t size, layer_size; uint32_t layers, bpb; } L;
    nvn_texdesc d;
    uint64_t serial;
    uint32_t pool_flags;
} tex_t;
typedef struct { uint32_t set_format, set_target, set_layers, set_levels;
    int format, target; uint32_t base_level, nlevels, min_layer, nlayers; } view_t;
typedef struct { uint64_t addr; int gone; } VkTexImage;
typedef struct {
    const tex_t *tex;
    const VkTexImage *img;
    VkImage image;
} VkExecTarget;
#include "vk_cpu_sample.h"
#include "vk_texture_material.h"
#include "resource_texture_source.h"

typedef struct { const uint8_t *bytes; uint64_t size; TextureSourceStamp stamp; RcRegistryReadVersion version; } MaterialSource;
typedef struct TextureUseBatch TextureUseBatch;
typedef struct TextureImagePublication TextureImagePublication;
typedef struct Tex {
    TextureMaterial *material;
    struct Tex *next_at;
    struct { VkImage image; int gpu_owned; } pub;
    int material_writable, superseded, overwritten;
    TextureSourceStamp source_stamp;
    RcRegistryReadVersion material_version;
    TextureSourceAuthority source_committed_authority;
} Tex;
typedef struct { uint64_t addr; } TexKey;
typedef struct { tex_t t; const Tex *ce; uint64_t cpu_sample_mapping; uint32_t cgen; } TexSlot;
static TexSlot tslots[1];
static int by_key, by_addr;
static uint64_t sinfo[1];
static uint32_t agen[1] = {7};
static const Tex *key_owner, *address_owner;
int vk_cpu_sample_candidate_locked(int slot) { return slot == 0 && tslots[0].cpu_sample_mapping; }
static void make_key(const tex_t *texture, TexKey *key) { key->addr = (uintptr_t)texture->mem; }
static const Tex *nvn_hm_get(const int *map, const void *key) {
    (void)key;
    assert(map == &by_key || map == &by_addr);
    return map == &by_key ? key_owner : address_owner;
}
static void content_defer_instance(TextureMaterialInstance *instance);
static void content_collect(uint64_t count) { (void)count; }
static uint64_t vk_exec_recording_fence(void);
static void lock(void) {}
static void unlock(void) {}
static _Noreturn void rt_fatal(const char *message, ...) { puts(message); abort(); }
#define RWT_REGION_CALL(region, expression) (expression)
#define RWT_REGION(scope, region) ((void)0)
#include "vk_texture_uses.h"

static unsigned retired[32];
static void content_defer_instance(TextureMaterialInstance *instance) {
    if (!texture_material_instance_defer_ready(instance)) return;
    content_use_image_remove(instance);
    TextureMaterialResidency old = texture_material_instance_defer_begin(instance);
    retired[old.image]++;
    texture_material_destroyed(instance);
    texture_material_instance_reap(instance);
}

static RcRegistry *registry;
static RcRegistry *rc_registry_runtime_test(void) { return registry; }
#define rc_registry_runtime rc_registry_runtime_test

static uint64_t submit_epoch = 1, mapping = 1, protection = 1;
static RcRegistryPosition position;
static VkBuffer backing_buffer = 20;
static unsigned block_reads;
static int same_operation_writer, mapped = 1;
static _Alignas(8) uint8_t guest[512];
static RtGuestLayout layout;

static uint64_t vk_exec_recording_fence(void) { return position.scene; }
static RcRegistryPosition vk_exec_resource_position(void) { return position; }
static const RtGuestLayout *mem_layout(void) { return &layout; }
static int mem_mapping_range_unchanged(uint64_t address, uint64_t size, uint64_t cutoff) {
    assert(address == (uintptr_t)guest && size == sizeof guest);
    return cutoff == mapping;
}
static int mem_protection_range_unchanged(uint64_t address, uint64_t size, uint64_t cutoff) {
    assert(address == (uintptr_t)guest && size == sizeof guest);
    return cutoff == protection;
}
static int mem_read_hold(uint64_t address, uint64_t size) {
    assert(address == (uintptr_t)guest && size == sizeof guest);
    block_reads++;
    return mapped;
}
static void mem_read_release(void) {}
static int vk_mem_lookup(uint64_t address, uint64_t size, VkMemSpan *span) {
    assert(address == (uintptr_t)guest && size == sizeof guest);
    *span = (VkMemSpan){.buffer = backing_buffer, .offset = 4096};
    return mapped;
}
static int vk_mem_shadow_storage(void) { return 0; }
static int vk_mem_cpu_visible_span(const VkMemSpan *span, uint64_t address, uint64_t size) {
    assert(address == (uintptr_t)guest && size == sizeof guest);
    return span->buffer == backing_buffer;
}
static int vk_exec_effects_read_allowed(uint64_t address, uint64_t size) {
    assert(address == (uintptr_t)guest && size == sizeof guest);
    return !same_operation_writer;
}

enum { VK_IMAGE_LAYOUT_GENERAL = 1 };
typedef struct { VkCpuSampleRead read; uint32_t descriptor; } CpuDrawSample;
typedef struct {
    unsigned cpu_sample_count;
    CpuDrawSample cpu_samples[1];
    VkImage bind_images[1];
    struct { struct { VkImageView imageView; int imageLayout; } image; } bind_d[1];
} DrawCtx;
typedef struct VkExec {
    DrawCtx *dc;
    uint32_t pass_ncolor;
    VkExecTarget color[1], depth;
} VkExec;
static void vk_texture_lock(void) { lock(); }
static void vk_texture_unlock(void) { unlock(); }

enum { NVN_TEXTURE_TARGET_2D = 1, NVN_TEXTURE_TARGET_2D_ARRAY = 4, NVN_FORMAT_RGTC1_UNORM = 0x49,
       NVN_FORMAT_RGBA_ASTC_4x4 = 0x79, NVN_FORMAT_RGBA_ASTC_12x12_SRGB = 0x94,
       NVN_MEMORY_POOL_FLAGS_CPU_CACHED = 1, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED = 2,
       NVN_MEMORY_POOL_FLAGS_PHYSICAL = 4, NVN_MEMORY_POOL_FLAGS_VIRTUAL = 8, MATERIAL_LEVELS = 32 };
#define MATERIAL_SNAPSHOT_LIMIT (UINT64_C(32) << 20)
#define RT_ADDRESS_LIMIT UINT64_MAX
typedef struct { int vk, ideal, depth, stencil, expand_rgb, astc_bw; } TexVkFormat;
static uint32_t umax(uint32_t a, uint32_t b) { return a > b ? a : b; }
static int tex_mirrored(const tex_t *texture) { return texture->mem != NULL; }
static int nvn_tex_is_linear(const nvn_texdesc *description) { return !!(description->flags & 0x50); }
static int tex_vk_format(int format, TexVkFormat *native) {
    if (format != NVN_FORMAT_RGTC1_UNORM) return 0;
    *native = (TexVkFormat){.vk = 139, .ideal = 139};
    return 1;
}

/* candidate functions */

#define OK(result) assert((result) == RC_REGISTRY_OK)
static RcSourceRange source_range(void) { return (RcSourceRange){1, (uintptr_t)guest, sizeof guest}; }

static void attachment_disjointness(void) {
    RcSourceRange source = source_range();
    tex_t tex = {.mem = guest + sizeof guest, .L = {.size = 1024}};
    VkTexImage image = {(uintptr_t)tex.mem, 0};
    VkExecTarget target = {0};
    assert(cpu_sample_attachment_disjoint(source, 4, &target));
    target = (VkExecTarget){.tex = &tex, .img = &image, .image = 6};
    assert(cpu_sample_attachment_disjoint(source, 4, &target));
    assert(!cpu_sample_attachment_disjoint(source, 6, &target));
    tex.mem -= 1;
    assert(!cpu_sample_attachment_disjoint(source, 4, &target));
    image.addr = (uintptr_t)tex.mem;
    assert(!cpu_sample_attachment_disjoint(source, 4, &target));
    tex.mem += 1;
    image.addr = (uintptr_t)tex.mem;
    image.gone = 1;
    assert(!cpu_sample_attachment_disjoint(source, 4, &target));
    image.gone = 0;
    target.tex = NULL;
    assert(!cpu_sample_attachment_disjoint(source, 4, &target));

    target.tex = &tex;
    VkExec ex = {.pass_ncolor = 1, .color = {target}};
    Tex primary = {.pub = {.image = 4}};
    Tex alias = {.pub = {.image = 9}};
    tslots[0] = (TexSlot){.t = {.mem = guest, .L = {.size = sizeof guest}, .d = {.target = NVN_TEXTURE_TARGET_2D}},
        .ce = &primary, .cpu_sample_mapping = mapping, .cgen = agen[0]};
    key_owner = address_owner = &primary;
    assert(vk_cpu_sample_feedback_disjoint_locked(0, 3, &ex));
    assert(!vk_cpu_sample_feedback_disjoint_locked(0, 259, &ex));
    tslots[0].t.d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    assert(!vk_cpu_sample_feedback_disjoint_locked(0, 3, &ex));
    assert(vk_cpu_sample_feedback_disjoint_locked(0, 259, &ex));
    ex.color[0].image = 4;
    assert(!vk_cpu_sample_feedback_disjoint_locked(0, 259, &ex));
    ex.color[0].image = 6;
    primary.next_at = &alias;
    assert(!vk_cpu_sample_feedback_disjoint_locked(0, 259, &ex));
    primary.next_at = NULL;
    tslots[0].ce = &alias;
    assert(!vk_cpu_sample_feedback_disjoint_locked(0, 259, &ex));
    tslots[0].ce = &primary;
    mapping++;
    assert(!vk_cpu_sample_feedback_disjoint_locked(0, 259, &ex));
    tslots[0].cpu_sample_mapping = mapping;
    assert(vk_cpu_sample_feedback_disjoint_locked(0, 259, &ex));
    key_owner = address_owner = NULL;
}

static void qualified_array_geometry(void) {
    tex_t native = {.mem = guest, .L = {3072, 1536, 2, 8},
        .d = {.target = NVN_TEXTURE_TARGET_2D_ARRAY, .format = NVN_FORMAT_RGTC1_UNORM,
              .width = 37, .height = 19, .depth = 2, .levels = 2},
        .serial = 7, .pool_flags = NVN_MEMORY_POOL_FLAGS_CPU_CACHED};
    view_t window = {.set_target = 1, .target = NVN_TEXTURE_TARGET_2D_ARRAY,
        .set_levels = 1, .base_level = 1, .nlevels = 1, .set_layers = 1, .min_layer = 1, .nlayers = 1};
    assert(cpu_sample_shape(&native, NULL));
    assert(cpu_sample_shape(&native, &window));
    window.min_layer = 2;
    assert(!cpu_sample_shape(&native, &window));
    window.min_layer = 1;
    window.base_level = 2;
    assert(!cpu_sample_shape(&native, &window));
    window.base_level = 1;
    window.target = NVN_TEXTURE_TARGET_2D;
    assert(!cpu_sample_shape(&native, &window));
    native.L.layer_size++;
    assert(!cpu_sample_shape(&native, NULL));
    native.L.layer_size--;
    native.d.levels = 33;
    assert(!cpu_sample_shape(&native, NULL));
    native.d.levels = 2;
    native.d.flags = 0x40;
    assert(!cpu_sample_shape(&native, NULL));
    native.d.flags = 0;
    native.d.format = NVN_FORMAT_RGBA_ASTC_4x4;
    assert(!cpu_sample_shape(&native, NULL));
    native.d.format = NVN_FORMAT_RGTC1_UNORM;
    native.d.width = native.d.height = native.d.levels = 1;
    assert(!cpu_sample_exact_block(&native));
    native.d.target = NVN_TEXTURE_TARGET_2D;
    native.d.depth = native.L.layers = 1;
    native.L.size = native.L.layer_size = 512;
    assert(cpu_sample_exact_block(&native));
}

static void observe(RcRegistrySource *source, uint64_t serial, RcRegistryReadObservation *permission) {
    OK(rc_registry_source_acquire(registry, serial, source_range(), source));
    OK(rc_registry_observe_at(registry, source->handle, submit_epoch, position, permission));
}

static void publish_sample(VkCpuSampleRead *read, RcRegistryReadObservation *permission, TextureMaterialLedger *ledger,
                           TextureMaterial *material, VkImage image, uint64_t serial, uint64_t upload) {
    read->position = position;
    read->address = (uintptr_t)guest;
    read->size = sizeof guest;
    read->mapping = mapping;
    read->protection = protection;
    read->serial = serial;
    VkMemSpan span;
    assert(cpu_sample_backing(read, &span) == CPU_SAMPLE_RAW_IMPORT);
    assert(span.buffer == backing_buffer && span.offset == 4096);
    read->backing_buffer = span.buffer;
    read->backing_offset = span.offset;
    uint8_t copied[sizeof guest];
    assert(cpu_sample_capture_bytes(read, &read->block, copied));
    assert(!memcmp(copied, guest, sizeof copied));
    assert(cpu_sample_read_permitted(read, permission));
    const ImgKey key = {139, 1, 1};
    assert(texture_material_init(material, ledger, image, (void *)(uintptr_t)1, &key, 512, 1));
    material->ready = 1;
    material->input = (RcPreparedInput){image, image, 1, image, RC_PROVIDER_CAPTURE};
    OK(rc_registry_read_commit(registry, permission, &material->input, &read->version));
    texture_material_set_upload(material, upload);
    content_use_image_add(material->resident.instance);
    read->image = image;
    read->view = image + 50;
    read->instance = material->resident.instance->value.id;
    read->upload = upload;
    Tex texture = {.material = material};
    content_use(&texture);
}

static void generic_material_decisions(void) {
    uint8_t old_bytes[sizeof guest];
    memset(guest, 0x29, sizeof guest);
    VkCpuSampleRead read = {.address = (uintptr_t)guest, .size = sizeof guest, .mapping = mapping,
        .protection = protection, .levels = 4};
    assert(cpu_sample_capture_bytes(&read, NULL, old_bytes));
    assert(!memcmp(guest, old_bytes, sizeof old_bytes) && !read.block);
    TextureSourceStamp cutoff = {.mapping = mapping, .protection = protection, .lineage = 3, .generation = 20};
    RcRegistryReadObservation origin = {.handle = {445, 4}, .position = {8, 4},
        .range = {1, (uintptr_t)guest, sizeof guest}, .content_revision = 6, .guard = 3};
    RcPreparedInput input = {2, 3, 1, 2, RC_PROVIDER_CAPTURE};
    MaterialSource provider = {.bytes = old_bytes, .size = sizeof old_bytes, .stamp = cutoff,
        .version = {.id = 44, .origin = origin, .input = input}};
    TextureMaterial material = {.ready = 1, .provider = &provider, .input = input, .resident = {.image = 7}};
    Tex entry = {.material = &material, .source_stamp = cutoff,
        .material_version = {.id = 55, .origin = origin, .input = input},
        .source_committed_authority = {.ordered = origin}};
    unsigned work = block_reads;
    const MaterialSource *retained = cpu_sample_provider(&entry, &read);
    assert(retained == &provider && cpu_sample_reuse_provider(&read, retained, TEX_SOURCE_CLEAN));
    assert(!cpu_sample_reuse_provider(&read, retained, TEX_SOURCE_DIRTY));
    assert(!cpu_sample_reuse_provider(&read, retained, TEX_SOURCE_UNKNOWN));
    assert(block_reads == work);
    entry.material_version.input.payload++;
    assert(!cpu_sample_provider(&entry, &read));
    entry.material_version.input = material.input;
    entry.source_stamp.mapping = 0;
    assert(!cpu_sample_provider(&entry, &read));
    entry.source_stamp = cutoff;
    entry.material_version = (RcRegistryReadVersion){0};
    assert(!cpu_sample_provider(&entry, &read));
    material.resident.image = 0;
    assert(cpu_sample_provider(&entry, &read) == &provider);
    assert(cpu_sample_reuse_provider(&read, &provider, TEX_SOURCE_CLEAN));
    assert(!cpu_sample_reuse_provider(&read, &provider, TEX_SOURCE_DIRTY));
    entry.source_committed_authority.ordered.handle.id++;
    assert(!cpu_sample_provider(&entry, &read));
    entry.source_committed_authority.ordered = origin;
    provider.version.input.payload++;
    assert(!cpu_sample_provider(&entry, &read));
    provider.version.input = input;
    guest[0] ^= 1;
    guest[300] ^= 1;
    uint8_t new_bytes[sizeof guest];
    assert(cpu_sample_capture_bytes(&read, NULL, new_bytes));
    assert(new_bytes[0] != old_bytes[0] && new_bytes[300] != old_bytes[300]);
    assert(old_bytes[0] == 0x29 && old_bytes[300] == 0x29);

    read.exact_block = 1;
    assert(cpu_sample_capture_bytes(&read, &read.block, NULL));
    assert(!cpu_sample_reuse_provider(&read, retained, TEX_SOURCE_CLEAN));
    memcpy(&read.block, old_bytes, sizeof read.block);
    assert(cpu_sample_reuse_provider(&read, retained, TEX_SOURCE_DIRTY));
    mapping++;
    assert(!cpu_sample_reuse_provider(&read, retained, TEX_SOURCE_CLEAN));
}

int main(void) {
    layout = (RtGuestLayout){.heap = {(uintptr_t)guest, sizeof guest}};
    qualified_array_geometry();
    attachment_disjointness();
    generic_material_decisions();
    memset(guest, 0, sizeof guest);
    registry = rc_registry_create((RcRegistryConfig){32, 32, 4});
    assert(registry);
    position = (RcRegistryPosition){1, 6};
    OK(rc_registry_declare_through(registry, (RcRegistryPosition){1, 12}));
    RcRegistryReadObservation permission;
    VkCpuSampleRead first = {0};
    observe(&first.source, 101, &permission);
    // BC4 index zero selects endpoint zero, so the initial original texel is 51/255.
    guest[0] = 51;
    guest[1] = 23;
    guest[100] = 87;
    TextureMaterialLedger ledger = {0};
    TextureMaterial old_material, new_material;
    publish_sample(&first, &permission, &ledger, &old_material, 1, 101, 9);
    assert((first.block & 255) == 51 && vk_cpu_sample_recordable_locked(&first));
    same_operation_writer = 1;
    assert(!cpu_sample_read_permitted(&first, &permission));
    same_operation_writer = 0;

    // Neither a CPU store nor an overlapping mapping/registration replacement updates the acquired image.
    guest[0] = 153;
    rc_registry_cpu_changed(registry, source_range());
    assert(!cpu_sample_read_permitted(&first, &permission));
    mapping++;
    backing_buffer++;
    rc_registry_range_gone(registry, source_range());
    VkMemSpan invalid;
    assert(cpu_sample_backing(&first, &invalid) == CPU_SAMPLE_REMAP);
    unsigned work = block_reads;
    DrawCtx draw = {.cpu_sample_count = 1, .cpu_samples = {{first, 0}}, .bind_images = {first.image}};
    draw.bind_d[0].image.imageView = first.view;
    draw.bind_d[0].image.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkExec exec = {.dc = &draw};
    cpu_sample_before_draw(&exec);
    assert(block_reads == work && (first.block & 255) == 51);
    VkCpuSampleRead wrong = first;
    wrong.upload++;
    assert(!vk_cpu_sample_recordable_locked(&wrong));
    wrong = first;
    wrong.position.ordinal++;
    assert(!vk_cpu_sample_recordable_locked(&wrong));
    vk_cpu_sample_release_locked(&first);
    assert(!first.source.id && !first.image);
    TextureUseBatch *earlier = vk_texture_uses_seal(1, 9);
    vk_texture_uses_handed(earlier);

    position = (RcRegistryPosition){2, 6};
    submit_epoch++;
    VkCpuSampleRead later = {0};
    OK(rc_registry_source_acquire(registry, 102, source_range(), &later.source));
    // Earlier ordered buffer writes and their cancellation use the real registry.
    RcRegistryWrite writer;
    OK(rc_registry_write_begin_at(registry, source_range(), RC_REGISTRY_BUFFER, (RcRegistryPosition){2, 3}, &writer));
    OK(rc_registry_declare_through(registry, (RcRegistryPosition){2, 12}));
    assert(rc_registry_observe_at(registry, later.source.handle, submit_epoch, position, &permission) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_cancel(registry, writer));
    OK(rc_registry_observe_at(registry, later.source.handle, submit_epoch, position, &permission));
    publish_sample(&later, &permission, &ledger, &new_material, 2, 102, 11);
    assert((later.block & 255) == 153 && vk_cpu_sample_recordable_locked(&later));
    assert(texture_material_release(&old_material, 1));
    assert(texture_material_release(&new_material, 1));
    TextureMaterialResidency old = texture_material_retire(&old_material);
    TextureMaterialResidency new = texture_material_retire(&new_material);
    assert(!texture_material_instance_defer_ready(old.instance));
    assert(!texture_material_instance_defer_ready(new.instance));
    TextureUseBatch *canceled = vk_texture_uses_seal(2, 11);
    vk_texture_uses_abandon(canceled);
    vk_texture_uses_cancel_unsubmitted(1);
    assert(texture_material_instance_defer_ready(new.instance));
    assert(!texture_material_instance_defer_ready(old.instance));
    content_defer_instance(new.instance);
    assert(retired[1] == 0 && retired[2] == 1);
    vk_texture_uses_complete(1, 11);
    content_defer_instance(old.instance);
    assert(retired[1] == 1 && retired[2] == 1 && !ledger.pending_bytes);
    vk_cpu_sample_release_locked(&later);
    assert(!texture_uses.batches && !texture_uses.nodes);
    rc_registry_destroy(registry);
    puts("Native array registration and restricted-view qualification, scoped snapshot/restore, remap, and exact recording lifetime passed.");
    return 0;
}
