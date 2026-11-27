#include <assert.h>
#include <stdint.h>
#include <string.h>

enum { VK_TABLE_SELECTION_ORDINARY = 5 };
enum { VT_ORD_SCOPE, VT_ORD_REGISTRATION, VT_ORD_WINNER, VT_ORD_LIFETIME, VT_ORD_BYTES,
       VT_ORD_PERMISSION, VT_ORD_SCHEDULE, VT_ORD_RACE, VT_ORD_ACCEPT_GLOBAL,
       VT_ORD_ACCEPT_RANGE, VT_ORD_RESULT_COUNT };
typedef uint64_t VkImage;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t backing, offset, size; } RcSourceRange;
typedef struct { uint64_t serial, address; struct { uint64_t size; } L; } Recipe;
typedef struct { Recipe t; int used, v, has_view; } TexSlot;
typedef struct { uint64_t addr; } TexKey;
typedef struct { uint64_t authority; } TextureBindingProof;
typedef struct { int ordinal; } RcRegistryReadObservation;
typedef struct { int queued; } Instance;
typedef struct {
    int ready, provider, input;
    struct { Instance *instance; VkImage image; } resident;
} TextureMaterial;
typedef struct Tex {
    Recipe t;
    struct { VkImage image; uint64_t addr; int gpu_owned, gone; } pub;
    int released, retiring, overwritten, superseded, gpu_dirty, uploaded, up_retry, material_writable;
    int content_revision, checked;
    struct { uint64_t id; int input; } material_version;
    TextureMaterial *material;
    RcRegistryReadObservation source_read_permission;
    TextureBindingProof binding_proof, pool_binding_proof;
    RcRegistryPosition pool_schedule_edge;
    int named_table_selected;
} Tex;
typedef struct { uint64_t serial; const Tex *resident; uint64_t source_bytes; unsigned kind; } VkTableSelection;
typedef struct { int current; } VkTextureTableCut;
typedef struct {
    Recipe descriptor;
    struct { uint64_t id; } handle;
    int view, has_view, finalized, wanted;
} ImageTableRegistration;
typedef struct {
    struct { struct { Instance *instance; } use; } *material;
    uint64_t native, key[3];
} VkTextureTableViewHold;

static VkTextureTableCut cut = {1};
static ImageTableRegistration registration;
static Tex tex, alias;
static Instance instance, alternate;
static TextureMaterial material;
static VkTextureTableViewHold hold;
static __typeof__(*hold.material) held_material;
static uint64_t bytes = 20, region_serial = 20;
static int tex_deferred, submit_epoch = 7, resolve_stale = 1;
static int choose_alias, scope_bad, schedule_bad, churn;

static int rt_knob(const char *key, const char *fallback) { return key && fallback ? 2 : 0; }
static int rc_range_valid(RcSourceRange x) { return x.backing && x.size; }
static int rc_range_equal(RcSourceRange a, RcSourceRange b) {
    return a.backing == b.backing && a.offset == b.offset && a.size == b.size;
}
static int vk_texture_table_cut_current_locked(const VkTextureTableCut *c) { return c && c->current; }
static const ImageTableRegistration *texture_table_registration_at_locked(const VkTextureTableCut *c, uint32_t cell,
    int *current) { *current = c->current; return cell == 2 ? &registration : NULL; }
static int nvn_gpu_only(uint64_t a) { return a >= UINT64_C(0x10000000); }
static int tex_mirrored(const Recipe *r) { return r->address != 0; }
static void make_key(const Recipe *r, TexKey *k) { k->addr = r->address; }
static Tex *slot_resident_choice(const TexSlot *s, const TexKey *k, int cpu, Tex **own, int *present) {
    assert(s->used && k->addr == s->t.address && cpu);
    *own = &tex;
    *present = 1;
    return choose_alias ? &alias : &tex;
}
static int from_storage(const Tex *e) { return e->t.address != 0; }
static int rc_input_equal(const int *a, const int *b) { return *a == *b; }
static int vk_native_image_hold_current(uint64_t native, VkImage image, uint64_t generation) {
    return native == 18 && image == 99 && generation == 3;
}
static uint64_t vk_mem_dependency_serial(void) { return bytes; }
static int vk_mem_dependency_range_unchanged(uint64_t addr, uint64_t size, uint64_t watermark) {
    assert(addr == 100 && size == 4);
    return region_serial <= watermark;
}
static RcRegistryPosition vk_exec_resource_position(void) { return (RcRegistryPosition){7, 12}; }
static int source_binding_current(Tex *e) {
    e->source_read_permission.ordinal = 12;
    e->binding_proof.authority = 8;
    return !scope_bad;
}
static int source_table_schedule(Tex *e, int ordered, RcRegistryPosition at, RcRegistryPosition *edge) {
    assert(ordered && at.ordinal == 12);
    e->pool_binding_proof.authority = 8;
    e->pool_schedule_edge = *edge = (RcRegistryPosition){7, 19};
    if (churn) region_serial = bytes + 1; // The range update can precede publication of the watermark.
    return !schedule_bad;
}
static int source_binding_proof_stable(TextureBindingProof *p) { return p->authority == 8; }
static int rc_registry_runtime(void) { return 1; }
static uint64_t rc_registry_authority_epoch(int r) { return r ? 8 : 0; }

#include "texture_table_ordinary_receipt.inc"

static int probe(int shadow, VkTableSelection *prior, RcRegistryPosition *edge) {
    return vk_texture_table_ordinary_read_locked(&cut, 2, 88, prior, (RcSourceRange){1, 100, 4}, 99, &hold, edge, shadow);
}

int main(void) {
    assert(vk_texture_table_ordinary_receipt_mode() == 2);
    registration = (ImageTableRegistration){.descriptor = {4, 100, {4}}, .handle = {88}};
    material = (TextureMaterial){.ready = 1, .provider = 1, .input = 4, .resident = {&instance, 99}};
    tex = (Tex){.t = registration.descriptor, .pub = {99, 100, 0, 0}, .uploaded = 1, .checked = 7,
        .material_version = {73, 4}, .material = &material};
    held_material.use.instance = &instance;
    hold = (VkTextureTableViewHold){&held_material, 18, {19, 3, 40}};
    VkTableSelection prior = {73, &tex, 20, VK_TABLE_SELECTION_ORDINARY};
    RcRegistryPosition edge;
    assert(probe(1, &prior, &edge) == VT_ORD_ACCEPT_GLOBAL && edge.ordinal == 19);
    assert(!tex.binding_proof.authority && !tex.pool_binding_proof.authority &&
           !tex.source_read_permission.ordinal && !tex.pool_schedule_edge.ordinal && !tex.named_table_selected);
    ++bytes; // Global activity outside the range.
    assert(probe(1, &prior, &edge) == VT_ORD_ACCEPT_RANGE && prior.source_bytes == bytes);
    region_serial = ++bytes; // Changed bytes with the same physical image, material instance, and hold.
    assert(probe(0, &prior, &edge) == VT_ORD_BYTES && tex.pub.image == 99);
    prior.source_bytes = bytes; // The normal producer has re-examined this source.
    scope_bad = 1;
    assert(probe(0, &prior, &edge) == VT_ORD_PERMISSION && !tex.source_read_permission.ordinal);
    scope_bad = 0;
    schedule_bad = 1;
    assert(probe(0, &prior, &edge) == VT_ORD_SCHEDULE && !tex.pool_binding_proof.authority);
    schedule_bad = 0;
    churn = 1;
    assert(probe(0, &prior, &edge) == VT_ORD_RACE && !tex.pool_schedule_edge.ordinal);
    churn = 0;
    assert(probe(1, &prior, &edge) == VT_ORD_BYTES); // Regional change precedes global publication.
    prior.source_bytes = ++bytes;
    choose_alias = 1;
    assert(probe(0, &prior, &edge) == VT_ORD_WINNER);
    choose_alias = 0;
    registration.wanted = 1;
    assert(probe(0, &prior, &edge) == VT_ORD_REGISTRATION);
    registration.wanted = 0;
    held_material.use.instance = &alternate;
    assert(probe(0, &prior, &edge) == VT_ORD_LIFETIME);
    held_material.use.instance = &instance;
    ++tex.material_version.id;
    assert(probe(0, &prior, &edge) == VT_ORD_LIFETIME);
    --tex.material_version.id;
    cut.current = 0;
    assert(probe(0, &prior, &edge) == VT_ORD_SCOPE);
    cut.current = 1;
    tex_deferred = 1;
    assert(probe(0, &prior, &edge) == VT_ORD_SCOPE);
    tex_deferred = 0;
    assert(probe(0, &prior, &edge) == VT_ORD_ACCEPT_GLOBAL && tex.named_table_selected &&
           !resolve_stale && tex.source_read_permission.ordinal == 12 && tex.pool_schedule_edge.ordinal == 19);
}
