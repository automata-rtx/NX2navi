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
typedef struct { uint8_t *mem; struct { uint64_t size; } L; } TestAttachmentTexture;
typedef struct { uint64_t addr; int gone; } TestAttachmentImage;
typedef struct {
    const TestAttachmentTexture *tex;
    const TestAttachmentImage *img;
    VkImage image;
} VkExecTarget;
#include "vk_cpu_sample.h"
#include "vk_texture_material.h"

typedef struct TextureUseBatch TextureUseBatch;
typedef struct TextureImagePublication TextureImagePublication;
typedef struct Tex {
    TextureMaterial *material;
    struct Tex *next_at;
    struct { VkImage image; int gpu_owned; } pub;
    int material_writable, superseded, overwritten;
} Tex;
typedef struct { uint64_t addr; } TexKey;
typedef struct { TestAttachmentTexture t; const Tex *ce; uint64_t cpu_sample_mapping; uint32_t cgen; } TexSlot;
static TexSlot tslots[1];
static int by_key, by_addr;
static uint64_t sinfo[1];
static uint32_t agen[1] = {7};
static const Tex *key_owner, *address_owner;
int vk_cpu_sample_candidate_locked(int slot) { return slot == 0 && tslots[0].cpu_sample_mapping; }
static void make_key(const TestAttachmentTexture *texture, TexKey *key) { key->addr = (uintptr_t)texture->mem; }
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

typedef enum {
    CPU_SAMPLE_RAW_IMPORT, CPU_SAMPLE_INELIGIBLE_REGISTRATION, CPU_SAMPLE_ADDRESS_ALIAS, CPU_SAMPLE_GUEST_REGION,
    CPU_SAMPLE_REMAP, CPU_SAMPLE_PROTECTION, CPU_SAMPLE_POOL_MISSING, CPU_SAMPLE_SHADOW,
    CPU_SAMPLE_POOL_NOT_RAW, CPU_SAMPLE_SAME_OPERATION_WRITER, CPU_SAMPLE_REGISTRY_LEASE,
    CPU_SAMPLE_EARLIER_PRODUCER, CPU_SAMPLE_SOURCE_UNCERTAIN, CPU_SAMPLE_UNTRACKED, CPU_SAMPLE_CAPTURE_REFUSED,
    CPU_SAMPLE_READ_STALE, CPU_SAMPLE_UNAVAILABLE, CPU_SAMPLE_REASON_COUNT
} CpuSampleReason;

static int cpu_sample_attachment_disjoint(RcSourceRange source, VkImage sampled, const VkExecTarget *target) {
    if (!target->image) return 1;
    if (target->image == sampled || !target->tex || !target->img || target->img->gone) return 0;
    RcSourceRange attachment = {1, (uintptr_t)target->tex->mem, target->tex->L.size};
    // A target can name an alternate representation. When its original backing and represented address disagree,
    // leave both its current feedback decision and any sampled aliases with the working path.
    return attachment.offset == target->img->addr && rc_range_valid(attachment) && !rc_range_overlap(source, attachment);
}

int vk_cpu_sample_feedback_disjoint_locked(int id, const VkExec *ex) {
    if (!vk_cpu_sample_candidate_locked(id)) return 0;
    const TexSlot *slot = &tslots[id];
    const uint64_t address = (uintptr_t)slot->t.mem;
    RcSourceRange source = {1, address, slot->t.L.size};
    if (!mem_mapping_range_unchanged(address, source.size, slot->cpu_sample_mapping)) return 0;
    TexKey key;
    make_key(&slot->t, &key);
    const Tex *entry = nvn_hm_get(&by_key, &key);
    const Tex *alias = nvn_hm_get(&by_addr, &address);
    if ((alias && (alias != entry || alias->next_at)) || (entry &&
        (entry->pub.gpu_owned || entry->material_writable || entry->superseded || entry->overwritten))) return 0;
    // Even a still-valid cached resolution may be an alias. The direct class only owns its original entry.
    if (slot->ce && slot->cgen == agen[sinfo[id] & 0xffff] && slot->ce != entry) return 0;
    VkImage sampled = entry ? entry->pub.image : VK_NULL_HANDLE;
    for (uint32_t i = 0; i < ex->pass_ncolor; i++)
        if (!cpu_sample_attachment_disjoint(source, sampled, &ex->color[i])) return 0;
    return cpu_sample_attachment_disjoint(source, sampled, &ex->depth);
}

static int cpu_sample_range_contains(RtRange region, uint64_t address, uint64_t size) {
    return address >= region.base && address - region.base < region.size &&
        size <= region.size - (address - region.base);
}

static CpuSampleReason cpu_sample_backing(const VkCpuSampleRead *read, VkMemSpan *span) {
    const RtGuestLayout *layout = mem_layout();
    // The original import must cover ordinary address-backed guest memory. A moved stack source is unreadable
    // under mem_read_hold. Its destination, module storage and mapped NVN aliases lie outside this class.
    if (!cpu_sample_range_contains(layout->heap, read->address, read->size) &&
        !cpu_sample_range_contains(layout->alias, read->address, read->size)) return CPU_SAMPLE_GUEST_REGION;
    if (!mem_mapping_range_unchanged(read->address, read->size, read->mapping)) return CPU_SAMPLE_REMAP;
    if (!mem_protection_range_unchanged(read->address, read->size, read->protection)) return CPU_SAMPLE_PROTECTION;
    if (!vk_mem_lookup(read->address, read->size, span)) return CPU_SAMPLE_POOL_MISSING;
    if (vk_mem_cpu_visible_span(span, read->address, read->size)) return CPU_SAMPLE_RAW_IMPORT;
    return span->pool && !span->alloc && vk_mem_shadow_storage() ? CPU_SAMPLE_SHADOW : CPU_SAMPLE_POOL_NOT_RAW;
}

static int cpu_sample_capture_block(const VkCpuSampleRead *read, uint64_t *block, uint8_t *full) {
    if (!mem_read_hold(read->address, read->size)) return 0;
    int current = mem_mapping_range_unchanged(read->address, read->size, read->mapping) &&
        mem_protection_range_unchanged(read->address, read->size, read->protection);
    if (current) {
        // The first block is at byte zero in both pitched and block-linear level zero. Capture the bytes used by
        // the sampler with one aligned load. A mapping hold permits CPU stores. Padding belongs to the saved
        // upload recipe and cannot change the sampled texel.
        *block = __atomic_load_n((const uint64_t *)(uintptr_t)read->address, __ATOMIC_RELAXED);
        if (full) {
            memcpy(full, (const void *)(uintptr_t)read->address, (size_t)read->size);
            memcpy(full, block, sizeof *block);
        }
    }
    mem_read_release();
    return current;
}

static int cpu_sample_read_permitted(const VkCpuSampleRead *read, const RcRegistryReadObservation *original) {
    RcRegistryReadObservation current;
    return vk_exec_effects_read_allowed(read->address, read->size) &&
        rc_registry_read_revalidate(rc_registry_runtime(), original, submit_epoch,
            vk_exec_resource_position(), &current) == RC_REGISTRY_OK;
}

void vk_cpu_sample_release_locked(VkCpuSampleRead *read) {
    if (read->source.id) rc_registry_source_release(rc_registry_runtime(), &read->source);
    *read = (VkCpuSampleRead){0};
}

int vk_cpu_sample_recordable_locked(const VkCpuSampleRead *read) {
    uint64_t fence = vk_exec_recording_fence();
    if (!read->version.id || !read->view || read->position.scene != fence ||
        rc_registry_position_compare(read->position, vk_exec_resource_position())) return 0;
    TextureMaterialInstance *instance = content_use_image_find(read->image);
    TextureUseBatch *batch = texture_use_active(fence, 0);
    // The original source observation has already selected immutable bytes for this draw. The recording consumes
    // that exact image even if the guest later writes the address, remaps it or replaces the descriptor slot.
    return instance && instance->value.id == read->instance && instance->upload_sequence == read->upload &&
        rc_input_equal(&instance->material->input, &read->version.input) && batch && texture_use_find(batch->buckets, instance);
}

static void cpu_sample_before_draw(const VkExec *ex) {
    const DrawCtx *draw = ex->dc;
    if (!draw->cpu_sample_count) return;
    int recordable = 1;
    vk_texture_lock();
    for (uint32_t i = 0; recordable && i < draw->cpu_sample_count; i++) {
        const CpuDrawSample *binding = &draw->cpu_samples[i];
        recordable = draw->bind_images[binding->descriptor] == binding->read.image &&
            draw->bind_d[binding->descriptor].image.imageView == binding->read.view &&
            draw->bind_d[binding->descriptor].image.imageLayout == VK_IMAGE_LAYOUT_GENERAL &&
            vk_cpu_sample_recordable_locked(&binding->read);
    }
    vk_texture_unlock();
    if (!recordable) rt_fatal("vk: recorded descriptor lost its acquired CPU sample version");
}

#define OK(result) assert((result) == RC_REGISTRY_OK)
static RcSourceRange source_range(void) { return (RcSourceRange){1, (uintptr_t)guest, sizeof guest}; }

static void attachment_disjointness(void) {
    RcSourceRange source = source_range();
    TestAttachmentTexture tex = {guest + sizeof guest, {1024}};
    TestAttachmentImage image = {(uintptr_t)tex.mem, 0};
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
    tslots[0] = (TexSlot){.t = {guest, {sizeof guest}}, .ce = &primary, .cpu_sample_mapping = mapping, .cgen = agen[0]};
    key_owner = address_owner = &primary;
    assert(vk_cpu_sample_feedback_disjoint_locked(0, &ex));
    ex.color[0].image = 4;
    assert(!vk_cpu_sample_feedback_disjoint_locked(0, &ex));
    ex.color[0].image = 6;
    primary.next_at = &alias;
    assert(!vk_cpu_sample_feedback_disjoint_locked(0, &ex));
    primary.next_at = NULL;
    tslots[0].ce = &alias;
    assert(!vk_cpu_sample_feedback_disjoint_locked(0, &ex));
    tslots[0].ce = &primary;
    mapping++;
    assert(!vk_cpu_sample_feedback_disjoint_locked(0, &ex));
    tslots[0].cpu_sample_mapping = mapping;
    assert(vk_cpu_sample_feedback_disjoint_locked(0, &ex));
    key_owner = address_owner = NULL;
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
    assert(cpu_sample_capture_block(read, &read->block, copied));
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

int main(void) {
    layout = (RtGuestLayout){.heap = {(uintptr_t)guest, sizeof guest}};
    attachment_disjointness();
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
    puts("Attachment, alias and remap rechecks, original/replacement BC4 texels, ordered-writer refusal, exact issue and in-flight cancellation passed.");
    return 0;
}
