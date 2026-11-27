#include <assert.h>
#include <stdio.h>

#define RC_REGISTRY_SINGLE_THREADED 1
#include "resource_core_registry.c"
#include "resource_texture_source.h"
#include "texture_source.h"

typedef struct { uint32_t vk; } Format;
typedef struct { Format format; } MaterialSource;
typedef struct TextureMaterial TextureMaterial;
typedef struct {
    struct { uint64_t image, id; } value;
    uint64_t upload_sequence;
    TextureMaterial *material;
    unsigned holds;
} TextureMaterialInstance;
typedef struct {
    TextureMaterialInstance *instance;
} TextureMaterialUse;
typedef struct { TextureMaterialUse use; } TextureUseNode;
struct TextureMaterial {
    RcPreparedInput input;
    struct { TextureMaterialInstance *instance; uint64_t image; } resident;
    struct { uint32_t format; } key;
};
typedef struct {
    struct { uint64_t image; uint32_t format; } pub;
    struct { uint64_t serial; } t;
    int released, uploaded, up_retry;
    TextureMaterial *material;
    RcRegistryReadVersion material_version;
    RcRegistrySource source_registration;
    TextureSourceStamp source_stamp, source_authority_stamp;
    TextureSourceAuthority source_authority, source_committed_authority;
    const TextureSourceSpan *source_spans;
    uint32_t source_count;
} Tex;
typedef struct {
    uint64_t serial, address, size, scope, block, image, view, instance, upload;
    uint32_t format;
    RcRegistrySource source;
    struct VkCpuSampleRetryHold *retry_hold;
    RcRegistryPosition position;
    TextureSourceStamp observation;
    RcRegistryReadVersion version;
    int astc_policy, exact_block;
} VkCpuSampleRead;
typedef struct { TextureUseNode *buckets; } TextureUseBatch;

static const unsigned submit_epoch = 1;
static const int route_cadence_on = 0;
static uint64_t kern_now_ns(void) { assert(0); return 0; }
static uint64_t recording_fence = 1;
static unsigned guest_generation = 1, observations;
static int exact_block_equal = 1, operation_allows = 1;
static RcRegistry *change_during_observation;
static RcRegistry *registry;
static RcRegistryPosition recording_position;
static TextureUseBatch batch;
static TextureUseNode transferred;
static TextureMaterialInstance *image_instance;
static const MaterialSource provider = {.format.vk = 7};

static int cpu_sample_entry_shape(const Tex *entry, const VkCpuSampleRead *read) { return 1; }
static int content_image_eligible(const Tex *entry) { return 1; }
static const MaterialSource *cpu_sample_provider(const Tex *entry, const VkCpuSampleRead *read) { return &provider; }
static uint64_t vk_exec_recording_fence(void) { return recording_fence; }
static RcRegistryPosition vk_exec_resource_position(void) { return recording_position; }
static int vk_exec_effects_read_allowed(uint64_t address, uint64_t size) { return operation_allows; }
static TextureUseBatch *texture_use_active(uint64_t fence, int create) { return &batch; }
static TextureUseNode *texture_use_find(TextureUseNode *node, const TextureMaterialInstance *instance) {
    return node && node->use.instance == instance ? node : NULL;
}
static TextureMaterialInstance *content_use_image_find(uint64_t image) {
    return image_instance->holds && image_instance->value.image == image ? image_instance : NULL;
}
static int texture_material_use_fork(const TextureMaterialUse *from, TextureMaterialUse *to) {
    assert(from->instance && from->instance->holds && !to->instance);
    to->instance = from->instance;
    ++to->instance->holds;
    return 0;
}
static int texture_material_use_cancel(TextureMaterialUse *use) {
    assert(use->instance && use->instance->holds);
    --use->instance->holds;
    use->instance = NULL;
    return 0;
}
static void texture_material_require(int result) { assert(!result); }
static void texture_batch_insert(TextureUseBatch *target, TextureMaterialInstance *instance, const TextureMaterialUse *previous) {
    assert(target == &batch && instance == previous->instance);
    if (!texture_use_find(target->buckets, instance)) {
        assert(!target->buckets && !texture_material_use_fork(previous, &transferred.use));
        target->buckets = &transferred;
    }
}
static void rt_fatal(const char *message) { puts(message); abort(); }
static int cpu_sample_capture_bytes(const VkCpuSampleRead *read, uint64_t *block, void *all) {
    assert(!all);
    *block = 8;
    return 1;
}
static int cpu_sample_reuse_provider(const VkCpuSampleRead *read, const MaterialSource *m, int state) {
    assert(read->block == 8 && m == &provider && state == TEX_SOURCE_CLEAN);
    return exact_block_equal;
}
static int vk_mem_observe_subresources(uint64_t address, uint64_t size, const TextureSourceStamp *prior,
                                      uint32_t epoch, const TextureSourceSpan *spans, uint32_t count,
                                      TextureSourceObservation *out) {
    assert(epoch == submit_epoch && texture_source_spans_valid(size, spans, count));
    ++observations;
    *out = (TextureSourceObservation){.stamp = {1, 1, 1, guest_generation}};
    if (change_during_observation)
        assert(rc_registry_cpu_changed(change_during_observation, (RcSourceRange){1, address, size}) == RC_REGISTRY_OK);
    return prior->generation == guest_generation ? TEX_SOURCE_CLEAN : TEX_SOURCE_DIRTY;
}

#include "retained-sample-functions.h"

#define OK(call) assert((call) == RC_REGISTRY_OK)

int main(void) {
    registry = rc_registry_create((RcRegistryConfig){128, 16, 4});
    assert(registry);
    const RcSourceRange range = {1, 100, 16};
    const TextureSourceSpan span = {0, 16};
    TextureMaterial material = {.input = {1, 2, 3, 4, RC_PROVIDER_CAPTURE}, .key.format = 7};
    TextureMaterialInstance instance = {.value = {8, 10}, .upload_sequence = 9, .material = &material, .holds = 1};
    TextureUseNode recorded = {.use.instance = &instance};
    image_instance = &instance;
    material.resident.instance = &instance;
    material.resident.image = instance.value.image;
    Tex entry = {.pub = {8, 7}, .t.serial = 41, .uploaded = 1, .material = &material,
        .source_stamp = {1, 1, 1, 1}, .source_spans = &span, .source_count = 1};
    VkCpuSampleRead read = {.address = 100, .size = 16, .serial = 41, .astc_policy = 1};
    OK(rc_registry_source_acquire(registry, read.serial, range, &entry.source_registration));
    RcRegistryWrite writer;
    OK(rc_registry_write_begin_at(registry, range, RC_REGISTRY_BUFFER, (RcRegistryPosition){1, 2001}, &writer));
    OK(rc_registry_declare_through(registry, (RcRegistryPosition){1, 2}));
    OK(rc_registry_observe_at(registry, entry.source_registration.handle, submit_epoch,
        (RcRegistryPosition){1, 2}, &entry.source_authority.ordered));
    entry.source_committed_authority = entry.source_authority;
    OK(rc_registry_read_commit(registry, &entry.source_authority.ordered, &material.input, &entry.material_version));

    read.position = (RcRegistryPosition){1, 2};
    assert(!cpu_sample_read_retained(&entry, registry, &read) && observations == 0);
    batch.buckets = &recorded;
    const uint64_t visits = rc_registry_stats(registry).overlap_visits;
    for (uint64_t ordinal = 4; ordinal <= 2000; ordinal += 2) {
        read.position.ordinal = ordinal;
        OK(rc_registry_declare_through(registry, read.position));
        assert(cpu_sample_read_retained(&entry, registry, &read));
        assert(read.scope == submit_epoch && read.observation.generation == guest_generation);
        assert(read.version.id == entry.material_version.id && read.version.origin.position.ordinal == 2);
        assert(entry.source_authority.ordered.position.ordinal == ordinal);
    }
    RcRegistryStats stats = rc_registry_stats(registry);
    assert(stats.source_leases == 1 && stats.read_versions == 1 && stats.overlap_visits == visits && observations == 999);

    read.position.ordinal = 1998;
    assert(!cpu_sample_read_retained(&entry, registry, &read));
    read.position.ordinal = 2000;
    guest_generation++;
    assert(!cpu_sample_read_retained(&entry, registry, &read));
    guest_generation--;
    read.exact_block = 1;
    exact_block_equal = 0;
    assert(!cpu_sample_read_retained(&entry, registry, &read));
    exact_block_equal = 1;
    assert(cpu_sample_read_retained(&entry, registry, &read));
    operation_allows = 0;
    assert(!cpu_sample_read_retained(&entry, registry, &read));
    operation_allows = 1;
    assert(!cpu_sample_read_retained(&entry, registry, &(VkCpuSampleRead){.position = {2, 2}}));

    read.position.ordinal = 2002;
    OK(rc_registry_declare_through(registry, read.position));
    assert(!cpu_sample_read_retained(&entry, registry, &read));
    OK(rc_registry_write_cancel(registry, writer));
    assert(!cpu_sample_read_retained(&entry, registry, &read)); // Changing the schedule needs an ordinary read.
    OK(rc_registry_observe_at(registry, entry.source_registration.handle, submit_epoch, read.position,
        &entry.source_authority.ordered));
    TextureSourceAuthority prior = entry.source_authority;
    RcPreparedInput other = material.input;
    other.payload++;
    RcRegistryReadVersion version;
    OK(rc_registry_read_commit(registry, &prior.ordered, &other, &version));
    assert(!cpu_sample_read_retained(&entry, registry, &read)); // Another publication replaced the same source.
    OK(rc_registry_read_commit(registry, &prior.ordered, &material.input, &entry.material_version));
    assert(cpu_sample_read_retained(&entry, registry, &read));

    // Retry the original operation after a prefix seals and releases its recording hold. Even a
    // detached image must be explicitly carried across that boundary before binding the saved view.
    read.image = 8;
    read.view = 11;
    read.format = 7;
    read.instance = 10;
    read.upload = 9;
    recording_position = read.position;
    assert(vk_cpu_sample_recordable_locked(&read));
    assert(vk_cpu_sample_retry_pin_locked(&read) && instance.holds == 2);
    assert(vk_cpu_sample_retry_pin_locked(&read) && instance.holds == 2);
    VkCpuSampleRead moved = read;
    read.retry_hold = NULL;
    assert(!texture_material_use_cancel(&recorded.use) && instance.holds == 1);
    batch.buckets = NULL;
    material.resident.instance = NULL;
    assert(!vk_cpu_sample_recordable_locked(&moved));
    recording_position.ordinal += 2;
    assert(!vk_cpu_sample_retry_record_locked(&moved) && !batch.buckets);
    recording_position = moved.position;
    assert(vk_cpu_sample_retry_record_locked(&moved) && instance.holds == 2);
    assert(vk_cpu_sample_retry_record_locked(&moved) && instance.holds == 2);
    assert(vk_cpu_sample_recordable_locked(&moved));
    vk_cpu_sample_release_locked(&moved);
    assert(instance.holds == 1 && !moved.retry_hold);
    assert(!texture_material_use_cancel(&transferred.use) && !instance.holds);
    batch.buckets = &recorded;
    recorded.use.instance = &instance;
    instance.holds = 1;
    material.resident.instance = &instance;

    change_during_observation = registry;
    assert(!cpu_sample_read_retained(&entry, registry, &read));
    change_during_observation = NULL;
    assert(!cpu_sample_read_retained(&entry, registry, &read));
    RcRegistrySource stale = entry.source_registration;
    OK(rc_registry_source_release(registry, &entry.source_registration));
    entry.source_registration = stale;
    assert(!cpu_sample_read_retained(&entry, registry, &read));
    assert(!rc_registry_stats(registry).source_leases);
    assert(!texture_material_use_cancel(&recorded.use) && !instance.holds);
    rc_registry_destroy(registry);
    puts("Retained CPU sample checks passed");
    return 0;
}
