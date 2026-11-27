#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>

typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { int unused; } RcRegistry;
typedef int CpuSampleReason;
typedef int RcRegistryResult;
typedef struct { uint64_t backing, offset, size; } RcSourceRange;
typedef struct { uintptr_t buffer, offset; } VkMemSpan;
typedef struct { unsigned n; } TextureLayerPlan;
typedef struct { unsigned target, width, height, depth, levels, format; } Desc;
typedef struct {
    Desc d;
    struct { uint64_t size; unsigned layers; } L;
    char *mem;
    uint64_t serial;
} Recipe;
typedef struct { uint64_t image, format, gpu_owned; } Image;
typedef struct {
    struct { uint64_t astc_bc, astc_bw, astc_bh, astc_srgb, vk; } format;
    uint64_t stamp;
} MaterialSource;
typedef struct {
    const MaterialSource *provider;
    struct { struct Instance { struct { uint64_t id; } value; uint64_t upload_sequence; } *instance; uint64_t image; } resident;
    int input;
} TextureMaterial;
typedef struct Tex {
    struct Tex *next_at;
    Image pub;
    int gpu_dirty, material_writable, superseded, overwritten, uploaded, up_retry;
    TextureMaterial *material;
    unsigned char storage[8192];
} Tex;
typedef struct {
    Recipe t;
    uint64_t cpu_sample_mapping, cpu_sample_astc_policy, cview;
    Tex *ce;
    unsigned cgen, cepoch, sample_owned, cheld, cwant, chas_view;
    unsigned char reserve[80];
} TexSlot;
typedef struct { Tex *entry, *alias; } VkCpuSampleSelection;
typedef struct {
    const Image *image;
    uint64_t view;
    unsigned has_view;
} VkTextureSample;
typedef struct {
    RcRegistryPosition position;
    uint64_t registration, serial, address, size, mapping, protection, depth, width, height, levels, layers;
    uint64_t astc_policy, nvn_format, volume, segmented, exact_block, backing_buffer, backing_offset;
    uint64_t conversion, astc_width, astc_height, astc_srgb, format, image, instance, upload, cutoff;
    struct { uint64_t id; int input; } version;
    Image exact_image;
    int slot;
} VkCpuSampleRead;

enum { RC_REGISTRY_OK, RC_REGISTRY_INVALID, CPU_SAMPLE_RAW_IMPORT, CPU_SAMPLE_ADDRESS_ALIAS,
       CPU_SAMPLE_SAME_OPERATION_WRITER, CPU_SAMPLE_UNAVAILABLE, CPU_SAMPLE_BLOCKED,
       VK_TEXTURE_SAMPLE_READY, VK_TEXTURE_SAMPLE_FALLBACK, VK_TEXTURE_SAMPLE_DEFERRED, VK_TEXTURE_SAMPLE_UNAVAILABLE,
       NVN_TEXTURE_TARGET_3D };

static int named_table_preparing, pool_ctx, tex_deferred, route_cadence_on = 1;
static uint64_t sinfo[4], cpu_sample_source_reads;
static uint32_t agen[4], submit_epoch = 3;
static int touches, reason_code, reason_registry, release_count, usage, detached, slow_count;
static int case_id;
static RcRegistry registry_store;
static Tex main_entry;
static TexSlot slot;
static TexSlot *current_slot;
static VkCpuSampleSelection selected;

static RcRegistryPosition vk_exec_resource_position(void) { return (RcRegistryPosition){3, 20}; }
static int rc_registry_position_valid(RcRegistryPosition p) { return p.scene && p.ordinal; }
static uint64_t vk_exec_recording_fence(void) { return case_id == 4 ? 0 : 3; }
static uint64_t mem_protection_serial(void) { return 58; }
static int vk_exec_turn_due(void) { return case_id == 5 || (case_id == 8 && slow_count); }
static unsigned umax(unsigned a, unsigned b) { return a > b ? a : b; }
static int texture_layer_plan(const Recipe *r, TextureLayerPlan *p) { p->n = r->L.layers; return p->n > 1; }
static int cpu_sample_exact_block(const Recipe *r) { return r->L.size == 8; }
static VkCpuSampleSelection cpu_sample_source_selection_locked(const TexSlot *s, int id, int type) {
    assert(s && id == 1 && type == 0);
    return selected;
}
static CpuSampleReason cpu_sample_backing(const VkCpuSampleRead *r, VkMemSpan *s) {
    *s = (VkMemSpan){17, r->address};
    return case_id == 2 ? CPU_SAMPLE_BLOCKED : CPU_SAMPLE_RAW_IMPORT;
}
static int vk_exec_effects_read_allowed(uint64_t a, uint64_t n) { return a && n && case_id != 3; }
static RcRegistry *rc_registry_runtime(void) { return &registry_store; }
static __attribute__((noinline)) int cpu_sample_read_retained(Tex *e, RcRegistry *r, VkCpuSampleRead *read) {
    assert(r && e);
    if (case_id == 6 || case_id == 7 || case_id == 8) return 0;
    read->version.id = 88;
    read->version.input = e->material->input;
    return 1;
}
static int rc_input_equal(const int *a, const int *b) { return *a == *b; }
static int material_astc_source_matches(const Tex *e, const TextureMaterial *m, const MaterialSource *s,
                                        unsigned policy) {
    return e->material == m && m->provider == s && policy == 1;
}
static void vk_cpu_sample_release_locked(VkCpuSampleRead *r) { ++release_count; r->version.id = 0; }
static int vk_texture_deferred(void) { return tex_deferred; }
static int vk_device_is_lost(void) { return case_id == 11; }
static int vk_cpu_sample_cancel_locked(VkCpuSampleRead *r) { vk_cpu_sample_release_locked(r); return 365; }
static void cpu_sample_conversion_failed(const VkCpuSampleRead *r, int err, const char *why) {
    assert(r && err && why);
    ++usage;
}
#define VK_ERROR_FORMAT_NOT_SUPPORTED 1
static void cpu_sample_reason(const VkCpuSampleRead *r, CpuSampleReason reason, RcRegistryResult status) {
    assert(r);
    reason_code = reason;
    reason_registry = status;
}
static void content_use(Tex *e) { assert(e); ++usage; }
static void cpu_sample_detached_dispose(Tex *e) { assert(e && e != &main_entry); ++detached; }
static void touch(Tex *e) { assert(e); ++touches; }
static void slot_result_view(const TexSlot *s, const Tex *e, uint64_t *v, int *has_view) {
    *v = s->t.serial + e->pub.image;
    *has_view = 1;
}
static void sample_result(const TexSlot *s, VkTextureSample *p) {
    p->image = &s->ce->pub;
    p->view = s->cview;
    p->has_view = s->chas_view;
}

// This acquisition stand-in changes the live slot and can install a detached entry. The actual original and
// candidate source branches still own their original view selection, readiness test and release handling.
static __attribute__((noinline)) int setup_acquire(Tex **entry, Tex *frozen, VkCpuSampleRead *r) {
    ++slow_count;
    current_slot->t.serial += 100;
    if (case_id == 8) return 0;
    if (case_id == 7) {
        *frozen = main_entry;
        frozen->pub.format = 55;
        *entry = frozen;
    }
    r->version.id = 88;
    r->version.input = main_entry.material->input;
    return 1;
}
