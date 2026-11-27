#include <assert.h>
#include <stdint.h>
#include <stddef.h>

typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct {
    struct { uint64_t id; int input; } version;
    RcRegistryPosition position;
    uint64_t view, image, instance, upload;
    unsigned astc_policy, format;
} VkCpuSampleRead;
typedef struct {
    struct { uint64_t image, id; } value;
    struct { int input; struct { unsigned format; } key; } *material;
    uint64_t upload_sequence;
} TextureMaterialInstance;
typedef struct { TextureMaterialInstance *buckets[2]; } TextureUseBatch;
static TextureUseBatch batch;
static TextureMaterialInstance instance[2];
static RcRegistryPosition current = {5, 90};
static uint64_t current_fence = 5;
static int batches, images, uses, batch_live = 1;
static uint64_t vk_exec_recording_fence(void) { return current_fence; }
static RcRegistryPosition vk_exec_resource_position(void) { return current; }
static int rc_registry_position_compare(RcRegistryPosition a, RcRegistryPosition b) {
    return a.scene != b.scene || a.ordinal != b.ordinal;
}
static int rc_input_equal(const int *a, const int *b) { return *a == *b; }
static TextureMaterialInstance *content_use_image_find(uint64_t image) {
    ++images;
    for (unsigned i = 0; i < 2; ++i) if (instance[i].value.image == image) return &instance[i];
    return NULL;
}
static TextureUseBatch *texture_use_active(uint64_t fence, int create) {
    assert(!create);
    ++batches;
    return batch_live && fence == 5 ? &batch : NULL;
}
static int texture_use_find(TextureMaterialInstance *const *buckets, const TextureMaterialInstance *r) {
    ++uses;
    return buckets[0] == r || buckets[1] == r;
}
