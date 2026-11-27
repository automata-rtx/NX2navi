#include <assert.h>
#include <stdio.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#define rc_registry_runtime unused_registry_runtime
#include "resource_core_registry.c"
#undef rc_registry_runtime
#include "resource_texture_source.h"
#include "texture_source.h"

typedef uint64_t VkImage, VkImageView;
typedef struct {
    RcPreparedInput input;
    struct { uint32_t format; } key;
    const void *provider;
} TextureMaterial;
typedef struct {
    struct { uint64_t id; } value;
    uint64_t upload_sequence;
    TextureMaterial *material;
} TextureMaterialInstance;
typedef struct { TextureMaterialInstance *buckets; } TextureUseBatch;
typedef struct {
    RcRegistryReadVersion version;
    RcRegistryPosition position;
    VkImage image;
    VkImageView view;
    uint64_t instance, upload;
    uint32_t format;
    uint8_t astc_policy;
} VkCpuSampleRead;
typedef struct {
    struct { uint64_t addr; } pub;
    struct { struct { uint64_t size; } L; } t;
    int released, source_blocked;
    uint32_t source_count;
    TextureSourceSpan *source_spans;
    TextureSourceStamp source_authority_stamp, source_stamp;
    TextureSourceAuthority source_authority, source_committed_authority;
    RcRegistryHandle source_handle;
    TextureMaterial *material;
} Tex;

static RcRegistry *registry;
static RcRegistryPosition position = {1, 2};
static uint32_t submit_epoch = 1, guest_generation = 1, observations;
static int operation_allows = 1, race_during_observation;
static int cpu_sample_observing = 1;
static RcRegistryResult cpu_sample_source_result;
static struct {
    uint32_t observed, blocked, source_capacity, source_stale, source_other;
    uint32_t observe_authority, observe_stale, observe_other, raced;
} resource_bridge;
static TextureMaterialInstance instance;
static TextureUseBatch batch = {&instance};

static RcRegistry *rc_registry_runtime(void) { return registry; }
static RcRegistryPosition vk_exec_resource_position(void) { return position; }
static uint64_t vk_exec_recording_fence(void) { return position.scene; }
static int vk_exec_effects_read_allowed(uint64_t address, uint64_t size) {
    assert(address == 100 && size == 16);
    return operation_allows;
}
static int source_spans_init(const Tex *e) { return e->source_count == 1; }
static RcRegistryResult source_registration_acquire(const Tex *e) {
    assert(e->source_handle.id);
    return RC_REGISTRY_OK;
}
static int vk_mem_observe_subresources(uint64_t address, uint64_t size, const TextureSourceStamp *prior,
                                      uint32_t epoch, const TextureSourceSpan *spans, uint32_t count,
                                      TextureSourceObservation *out) {
    assert(epoch == submit_epoch && texture_source_spans_valid(size, spans, count));
    observations++;
    out->stamp = (TextureSourceStamp){1, 1, 1, guest_generation};
    if (race_during_observation)
        assert(rc_registry_cpu_changed(registry, (RcSourceRange){1, address, size}) == RC_REGISTRY_OK);
    return prior && prior->generation == guest_generation ? TEX_SOURCE_CLEAN : TEX_SOURCE_DIRTY;
}
static int content_layers_observe(const Tex *e, const TextureSourceObservation *out) {
    assert(e->material && texture_source_stamp_valid(&out->stamp));
    return TEX_SOURCE_CLEAN;
}
static TextureMaterialInstance *content_use_image_find(VkImage image) { return image == 8 ? &instance : NULL; }
static TextureUseBatch *texture_use_active(uint64_t fence, int create) {
    assert(!create);
    return fence == 1 ? &batch : NULL;
}
static int texture_use_find(TextureMaterialInstance *buckets, const TextureMaterialInstance *value) {
    return buckets == value;
}

#include "direct-material-functions.h"

int main(void) {
    registry = rc_registry_create((RcRegistryConfig){128, 16, 4});
    assert(registry);
    const RcSourceRange range = {1, 100, 16};
    RcRegistrySource entry = {0}, lease = {0};
    RcRegistryReadObservation permission;
    TextureSourceSpan span = {0, 16};
    Tex e = {.pub.addr = 100, .t.L.size = 16, .source_spans = &span, .source_count = 1};
    TextureSourceObservation observed;
    assert(rc_registry_source_acquire(registry, 41, range, &entry) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry, (RcRegistryPosition){1, 6}) == RC_REGISTRY_OK);
    e.source_handle = entry.handle;
    assert(source_observe_acquired(&e, NULL, &observed, NULL) == TEX_SOURCE_DIRTY);
    e.source_stamp = observed.stamp;
    e.source_committed_authority = e.source_authority;
    position.ordinal = 4;
    assert(rc_registry_source_read_reuse(registry, 41, range, &entry, &e.source_authority.ordered,
        submit_epoch, position, &lease, &permission) == RC_REGISTRY_OK);
    assert(source_observe_acquired(&e, &e.source_stamp, &observed, &permission) == TEX_SOURCE_CLEAN);
    assert(observations == 2);
    guest_generation++;
    assert(source_observe_acquired(&e, &e.source_stamp, &observed, &permission) == TEX_SOURCE_DIRTY);
    assert(observations == 3);
    operation_allows = 0;
    assert(source_observe_acquired(&e, &e.source_stamp, &observed, &permission) == TEX_SOURCE_UNKNOWN);
    assert(e.source_blocked && observations == 3);
    operation_allows = 1;
    race_during_observation = 1;
    assert(source_observe_acquired(&e, &e.source_stamp, &observed, &permission) == TEX_SOURCE_UNKNOWN);
    assert(e.source_blocked && !observed.stamp.generation && cpu_sample_source_result == RC_REGISTRY_STALE);
    race_during_observation = 0;
    assert(source_observe_acquired(&e, &e.source_stamp, &observed, NULL) == TEX_SOURCE_DIRTY);

    TextureMaterial material = {.input = {1, 2, 3, 4, RC_PROVIDER_CAPTURE}, .key.format = 7};
    instance = (TextureMaterialInstance){.value.id = 9, .upload_sequence = 10, .material = &material};
    VkCpuSampleRead read = {.position = position, .image = 8, .view = 11, .instance = 9,
        .upload = 10, .astc_policy = 1, .format = 7};
    assert(rc_registry_read_commit(registry, &e.source_authority.ordered, &material.input,
        &read.version) == RC_REGISTRY_OK);
    assert(vk_cpu_sample_recordable_locked(&read));
    // A replay can keep the exact material if the current registration is no longer readable.
    assert(rc_registry_cpu_changed(registry, range) == RC_REGISTRY_OK);
    assert(vk_cpu_sample_recordable_locked(&read));
    instance.value.id++;
    assert(!vk_cpu_sample_recordable_locked(&read));
    instance.value.id--;
    instance.upload_sequence++;
    assert(!vk_cpu_sample_recordable_locked(&read));
    instance.upload_sequence--;
    material.input.payload++;
    assert(!vk_cpu_sample_recordable_locked(&read));
    material.input.payload--;
    batch.buckets = NULL;
    assert(!vk_cpu_sample_recordable_locked(&read));
    assert(rc_registry_source_release(registry, &lease) == RC_REGISTRY_OK);
    assert(rc_registry_source_release(registry, &entry) == RC_REGISTRY_OK);
    rc_registry_destroy(registry);
    puts("Direct material freshness, fallback and recording identity checks passed");
    return 0;
}
