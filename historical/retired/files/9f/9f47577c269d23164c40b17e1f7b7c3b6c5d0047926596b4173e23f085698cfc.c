#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "nvn_obj.h"
#include "nvn_pool_index.h"

typedef uintptr_t VkImage, VkImageView, VkBuffer, VkDeviceMemory;
typedef uint64_t VkDeviceSize;
typedef struct { VkDeviceMemory deviceMemory; VkDeviceSize offset, size; } VmaAllocationInfo;
typedef struct { VkDeviceSize size, alignment; } VkMemoryRequirements;
typedef void *VmaAllocation;
typedef int PlatRMutex, PlatOnce, PlatMutex;
#define PLAT_MUTEX_INIT 0
#define VK_NULL_HANDLE 0
enum { REC_VIEW, REC_IMAGE, REC_BUFFER, PLAT_ONCE_INIT };
#define NVN_VPOOL_PAGE UINT64_C(0x10000)
#define NVN_POOL_MAGIC MAGIC('P', 'O', 'O', 'L')

typedef struct {
    VkImage image;
    uint64_t addr;
    unsigned width, height, mirrored, format, type, usage, aspect, scale, skip, levels, layers, samples, gpu_owned, gone;
} VkTexImage;

#include "vk_native_custody.h"

static PlatRMutex cmd_lock;
static PlatOnce cmd_once = PLAT_ONCE_INIT;
static void cmd_init(void *ignored) { (void)ignored; }
static void plat_once(PlatOnce *once, void (*fn)(void *), void *ctx) {
    if (!*once) { *once = 1; fn(ctx); }
}
static void plat_rmutex_lock(PlatRMutex *mutex) { ++*mutex; }
static void plat_rmutex_unlock(PlatRMutex *mutex) { assert(*mutex); --*mutex; }
static void rt_fatal(const char *what, ...) { fputs(what, stderr); abort(); }
static void rt_log(const char *what, ...) { (void)what; }
static int pool_lock;
static void plat_mutex_lock_shared(int *lock) { assert(!*lock); ++*lock; }
static void plat_mutex_unlock_shared(int *lock) { assert(*lock == 1); --*lock; }
static void plat_mutex_lock(int *lock) { plat_mutex_lock_shared(lock); }
static void plat_mutex_unlock(int *lock) { plat_mutex_unlock_shared(lock); }
static void lock(void) {}
static void unlock(void) {}
static uint64_t current_fence, done_seq, reached;
static uint64_t vk_exec_recording_fence(void) { return current_fence; }
static uint64_t vk_sync_fence_done(void) { return reached; }

static unsigned compat_views, destroyed_count;
static uintptr_t destroyed_handles[8];
void vk_defer_view(VkImageView view) { assert(view); ++compat_views; }
static void vkDestroyImageView(int device, VkImageView view, void *alloc) {
    assert(device && !alloc && destroyed_count < 8);
    destroyed_handles[destroyed_count++] = view;
}
static void vkDestroyImage(int device, VkImage image, void *alloc) {
    vkDestroyImageView(device, image, alloc);
}
static void resource_core_vma_destroy_image(int vma, VkImage image, VmaAllocation alloc) {
    assert(alloc);
    vkDestroyImage(vma, image, NULL);
}
static void resource_core_vma_destroy_buffer(int vma, VkBuffer buf, VmaAllocation alloc) {
    resource_core_vma_destroy_image(vma, buf, alloc);
}
typedef struct { int device, timeline, vma; } VkCtx;
static void retire(VkCtx *ctx, int wait) { assert(ctx && !wait); }
static int npwait, ndead;
static void pool_wait_collect(uint64_t tl) { assert(0 && tl); }
static void vkGetSemaphoreCounterValue(int device, int timeline, uint64_t *tl) {
    assert(device && timeline);
    *tl = reached;
}
static uint64_t reclaim_pending_bytes;
static void rec_check_handle(int type, uint64_t handle, int phase, uint64_t fence, uint64_t done) {
    assert(type <= REC_BUFFER && handle && phase == 1 && done >= fence);
}
static void grow(void **arr, int *cap, size_t elem) {
    *cap = *cap ? *cap * 2 : 16;
    *arr = realloc(*arr, (size_t)*cap * elem);
    assert(*arr);
}

#include "vk_native_custody_memory.inc"

/* collector */

typedef struct TextureMaterialInstance { uint64_t upload_sequence; } TextureMaterialInstance;
typedef struct TextureMaterialUse { TextureMaterialInstance *instance; } TextureMaterialUse;
typedef struct TextureUseNode { TextureMaterialUse use; struct TextureUseNode *next; } TextureUseNode;
typedef struct TextureUseBatch TextureUseBatch;
typedef struct { int unused; } RcLifetimeCompletion;
enum { TEXTURE_MATERIAL_GRAPHICS_DOMAIN = 1 };
static void content_collect(uint64_t target) { assert(target); }
static void texture_use_nodes_cancel(TextureUseNode *head) { assert(!head); }
static void texture_use_unlink(TextureUseNode *node) { assert(!node); }
static void texture_material_require(int result) { assert(!result); }
static int rc_lifetime_completion_add(RcLifetimeCompletion *done, unsigned domain, uint64_t fence) {
    assert(done && domain && fence);
    return 0;
}
static int texture_material_use_submit(TextureMaterialUse *use, uint64_t upload, RcLifetimeCompletion *done) {
    assert(!use && upload && done);
    return 0;
}
static int texture_material_use_complete(TextureMaterialUse *use, uint64_t upload, RcLifetimeCompletion *done) {
    return texture_material_use_submit(use, upload, done);
}
typedef struct Tex Tex;
typedef struct {
    int used, chas_view, finalized, has_view;
    uint32_t cgen;
    tex_t t;
    Tex *ce;
    view_t cview, v;
} TexSlot;
static TexSlot tslots[1] = {{.used = 1, .t = {.mem = (uint8_t *)0x8000, .serial = 11, .d.target = NVN_TEXTURE_TARGET_2D}}};
static int ntslots = 1;
static uint64_t sinfo[] = {13u << 16};
static uint32_t agen[1];
static int nvn_gpu_only(uintptr_t ptr) { return ptr >= 0x8000; }

enum { POOL_PHYS, POOL_VIRT };
typedef struct PoolRec PoolRec;
typedef struct { PoolRec *phys; uint64_t off; } VPage;
struct PoolRec {
    const pool_t *key;
    int kind;
    uint32_t flags;
    uint64_t lo, size;
    VmaAllocation alloc;
    RcBackingId placement_backing;
    RcBackingMapId placement_window;
    uint64_t placement_serial_cut;
    VkDeviceMemory placement_memory;
    VkDeviceSize placement_offset, placement_size;
    VPage *pt;
    uint64_t npages;
};
static pidx pool_index;
static uint64_t pool_gen, gpa_publications;
static RcBackingStore *placement_topology;
static PoolRec *phys_list[2];
static int nphys;
static uint64_t next_object_serial, sealed_through = UINT64_MAX;
RcRegistry *rc_registry_runtime(void);
int rc_registry_position_open(RcRegistry *r, RcRegistryPosition position) {
    (void)r; return position.ordinal <= sealed_through;
}
int vk_texture_image_live_locked(const VkTexImage *image) { return image->image != 0; }
static uint64_t nvn_object_serial_cut(void) { return next_object_serial; }
static void gpa_map_virtual(PoolRec *pool, uint64_t lo, uint64_t hi, PoolRec *physical, uint64_t off) {
    assert(pool_lock && lo >= pool->lo && hi <= pool->lo + pool->size);
    if (physical) assert(off + (hi - lo) <= physical->size);
    gpa_publications++;
}

/* mapping */
/* placement check */
/* batch */

typedef struct { uintptr_t x[32]; } Cpu;
typedef struct {
    const char *name;
    int (*pool_init)(pool_t *);
    int (*pool_map_virtual)(pool_t *, int, const void *);
} GfxBackend;
static int mock_pool_init(pool_t *);
static const GfxBackend *gfx_backend(void) {
    static const GfxBackend backend = {"fixture", mock_pool_init, vk_pool_map_virtual};
    return &backend;
}
static void *arg_p(Cpu *c, int i) { return (void *)c->x[i]; }
static uint64_t arg_x(Cpu *c, int i) { return c->x[i]; }
static void ret_x(Cpu *c, uint64_t result) { c->x[0] = result; }
enum { NVN_BLOCKING_EXTRACTED = 0 };
#define NVN_BLOCKING() ((void)NVN_BLOCKING_EXTRACTED)
#define NVN_LOG(...) ((void)0)
static pidx guest_pool_index;
static uint64_t next_guest_window;
static uint64_t released_window;
static unsigned forgot_motion;
static int pool_place(pool_t *p) {
    p->mem = (void *)(uintptr_t)next_guest_window;
    p->span = p->size;
    return next_guest_window != 0;
}
static void gva_free(uint64_t address) { released_window = address; }
static void motion_owner_forget_range(uint64_t address, uint64_t size) { assert(address && size); forgot_motion++; }

/* guest API */

static int backend_refuse;
static uint8_t *backend_old, *backend_staged;
static int mock_pool_init(pool_t *key) {
    const pool_t *setup = nvn_pool_setup_for(key);
    assert(setup != key && setup->magic == NVN_POOL_MAGIC);
    backend_old = key->mem;
    backend_staged = setup->mem;
    return !backend_refuse;
}

static int guest_map(pool_t *window, int n, const nvn_mapping_t *request) {
    Cpu c = {{(uintptr_t)window, n, (uintptr_t)request}};
    nvnMemoryPoolMapVirtual(&c);
    return (int)c.x[0];
}

enum { VK_IMAGE_TYPE_2D = 1, VK_FORMAT_R8G8B8A8_UNORM = 37, VK_IMAGE_ASPECT_COLOR_BIT = 1,
       VK_IMAGE_USAGE_STORAGE_BIT = 8, VK_TEXTURE_BINDING_SOURCE = 2,
       VK_TEXTURE_BINDING_LEGACY = 4 };

typedef struct TextureFlat3D {
    VkTexImage image;
    struct TextureFlat3D *next;
    uint32_t layer;
} TextureFlat3D;
struct Tex {
    VkTexImage pub;
    tex_t t;
    VkNativePlacement native_placement;
    VmaAllocation alloc, bound_to;
    TextureFlat3D *flat3d;
    int released, retiring, up_retry, superseded, uploaded, material_writable;
    uint64_t content_revision, checked, checked_authority;
    RcRegistryPosition compatibility_position;
    RcRegistryReadObservation source_read_permission;
};
static unsigned submit_epoch;
static struct {
    uint64_t calls, absent, direct_gpu, finalized, ordinary, compatibility, same_operation;
    uint64_t invalid_slot, stale_slot, image_mismatch, not_ready, ordinary_refused, compatibility_refused;
} binding_path;
static RcRegistryPosition vk_exec_resource_position(void) { return (RcRegistryPosition){1, 2}; }
static int from_storage(const Tex *entry) { (void)entry; return 0; }
static int tex_mirrored(const tex_t *t) { (void)t; return 0; }
static int flat3d_current(const Tex *e, const TextureFlat3D *copy, RcRegistryPosition pos, int strict) {
    (void)e; (void)copy; (void)pos; (void)strict; return 0;
}
static int source_binding_ordered(const Tex *e) { (void)e; return 0; }
static int source_binding_current(const Tex *e) { (void)e; return 0; }
static int source_binding_compat_receipt(Tex *e, RcRegistryPosition *position) { (void)e; (void)position; return 0; }
RcRegistry *rc_registry_runtime(void) { return NULL; }
uint64_t rc_registry_authority_epoch(RcRegistry *r) { (void)r; return 0; }

/* binding check */

static void test_retirement(void) {
    VkImage image = 7;
    VkImageView written = 8, sampled = 9;
    RcRegistryPosition cleared_at = {99, 2}, issued_at = {10, 4};
    VkNativeImageFact fact;
    uint64_t registration, serial, batch, same_batch;
    VkCtx ctx = {.device = 1, .timeline = 1, .vma = 1};
    current_fence = 10;
    vk_native_image_begin(image);
    vk_native_image_init(image, VK_NATIVE_INIT_ZERO_CLEAR, cleared_at, 0, 3);
    VkNativeImageHold *hold = vk_texture_native_use_locked(0, image, &registration, &serial, &batch, NULL);
    assert(hold && vk_native_image_busy(image) && registration == 13 && serial == 11 && batch == 1);
    assert(vk_texture_native_use_locked(0, image, &registration, &serial, &same_batch, NULL) == hold);
    assert(same_batch == batch && texture_uses.native_nodes == 1 && hold->uses == 1);
    assert(!vk_texture_native_use_locked(0, 999, &registration, &serial, &same_batch, NULL));
    VkNativeImageIssue issue = {.position = issued_at, .fence = current_fence, .batch = batch,
                                .program = 99, .view = written, .binding = 3};
    assert(vk_native_image_fact(hold, &fact, &issue));
    uint64_t first_generation = fact.generation;
    assert(first_generation && fact.init == VK_NATIVE_INIT_ZERO_CLEAR && fact.init_upload == 3);
    vk_native_image_effect(image, issued_at);
    assert(vk_native_image_fact(hold, &fact, NULL));
    assert(fact.producer.view == written && rc_registry_position_compare(fact.last_effect, issued_at) == 0);

    vk_defer_image_owned_view(image, written);
    vk_defer_image_owned_view(image, sampled);
    assert(!compat_views);
    dead = malloc(sizeof *dead);
    assert(dead);
    ndead = 1;
    dead[0] = (Dead){.kind = DEAD_IMAGE, .handle = image, .seq = 3, .tl = current_fence,
                     .native = native_image_detach(image)};
    assert(dead[0].native == hold && !vk_native_image_acquire(image));
    reached = 10;
    done_seq = 3;
    collect_locked_out(&ctx, NULL, NULL, NULL);
    assert(ndead == 1 && !destroyed_count);
    TextureUseBatch *sealed = vk_texture_uses_seal(10, 3);
    vk_texture_uses_complete(10, 3);
    collect_locked_out(&ctx, NULL, NULL, NULL);
    assert(ndead == 1 && !destroyed_count);
    vk_texture_uses_handed(sealed);
    vk_texture_uses_complete(10, 3);
    assert(!texture_uses.batches && !texture_uses.native_nodes);
    collect_locked_out(&ctx, NULL, NULL, NULL);
    assert(!ndead && destroyed_count == 3 && destroyed_handles[0] == sampled &&
        destroyed_handles[1] == written && destroyed_handles[2] == image);

    vk_native_image_begin(image);
    current_fence = 11;
    hold = vk_texture_native_use_locked(0, image, &registration, &serial, &batch, NULL);
    assert(hold && vk_native_image_fact(hold, &fact, NULL) && fact.generation != first_generation && !fact.producer.batch);
    vk_native_image_init(image, VK_NATIVE_INIT_BUFFER_COPY, (RcRegistryPosition){11, 2}, 11, 0);
    issue = (VkNativeImageIssue){.position = {11, 4}, .fence = 11, .batch = batch, .view = written};
    assert(vk_native_image_fact(hold, &fact, &issue) && fact.init == VK_NATIVE_INIT_BUFFER_COPY);
    TextureUseBatch *abandoned = vk_texture_uses_seal(11, 3);
    vk_texture_uses_abandon(abandoned);
    vk_texture_uses_cancel_unsubmitted(10);
    assert(!texture_uses.batches && !texture_uses.native_nodes && !vk_native_image_busy(image));
    hold = vk_texture_native_use_locked(0, image, &registration, &serial, &same_batch, NULL);
    assert(hold && same_batch != batch && vk_native_image_fact(hold, &fact, NULL) && fact.producer.batch == batch);
    vk_texture_uses_cancel(11);
    assert(!vk_native_image_busy(image) && !texture_uses.native_nodes);
    vk_defer_image_owned_view(image, sampled);
    assert(compat_views == 1);
    free(native_image_detach(image));
    free(dead);
    puts("Native image and exact views survive recording and hand-over, and abandoned uses release correctly.");
}

static void test_virtual_placement(void) {
    const uint64_t base = UINT64_C(0x8000000000), span = 410u << 20;
    const uint64_t offset = 0x3f48e00, size = 0xb64000;
    pool_t virtual_key = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1, .mem = (void *)(uintptr_t)base, .size = span};
    pool_t physical_key[2] = {
        {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .size = span},
        {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .size = span},
    };
    PoolRec window = {.key = &virtual_key, .kind = POOL_VIRT, .flags = 0x2a1, .lo = base, .size = span};
    PoolRec physical[2] = {
        {.key = &physical_key[0], .kind = POOL_PHYS, .flags = 0x18c, .size = span,
         .alloc = (void *)1, .placement_memory = 3, .placement_size = span},
        {.key = &physical_key[1], .kind = POOL_PHYS, .flags = 0x18c, .size = span,
         .alloc = (void *)2, .placement_memory = 4, .placement_size = span},
    };
    window.npages = span / NVN_VPOOL_PAGE;
    window.pt = calloc(window.npages, sizeof *window.pt);
    assert(window.pt);
    phys_list[0] = &physical[0];
    phys_list[1] = &physical[1];
    nphys = 2;
    next_object_serial = 100;
    assert(placement_pool_open(&window) && placement_pool_open(&physical[0]) && placement_pool_open(&physical[1]));
    const pidx_ent entry = {.lo = base, .hi = base + span, .key = &virtual_key, .buf = &window};
    assert(pidx_insert(&pool_index, &entry));
    nvn_mapping_t first = {.physical_pool = (const NVNmemoryPool *)&physical_key[0], .size = span};
    assert(guest_map(&virtual_key, 1, &first));
    tex_t texture = {.pool = &virtual_key, .pool_flags = 0x2a1, .off = offset,
                     .mem = (uint8_t *)(uintptr_t)(base + offset), .serial = 102,
                     .d = {.target = NVN_TEXTURE_TARGET_2D, .width = 2580, .height = 1080}, .L.size = size};
    VkNativeMapping original, selected;
    assert(vk_native_mapping_capture(&texture, &original));
    assert(original.interval.range.offset == offset && original.interval.range.size == size &&
           original.interval.address == base + offset && original.virtual_flags == 0x2a1 &&
           original.physical_flags == 0x18c && original.texture_serial_cut == 100);
    tex_t bad = texture;
    ++bad.off;
    assert(!vk_native_mapping_capture(&bad, &selected));
    bad = texture;
    bad.pool = &physical_key[0];
    assert(!vk_native_mapping_capture(&bad, &selected));
    bad = texture;
    bad.pool_flags = 0x2a0;
    assert(!vk_native_mapping_capture(&bad, &selected));
    bad = texture;
    bad.serial = 100;
    assert(!vk_native_mapping_capture(&bad, &selected));
    nvn_mapping_t invalid[2] = {first, first};
    invalid[1].virtual_offset = span;
    assert(!guest_map(&virtual_key, 2, invalid));
    assert(vk_native_mapping_capture(&texture, &selected) && vk_native_mapping_equal(&original, &selected));

    const VmaAllocationInfo allocation = {.deviceMemory = 5, .offset = 0x40000, .size = 0xc00000};
    const VkMemoryRequirements requirement = {.size = 0xbc0000, .alignment = 0x10000};
    assert(native_placement_independent(&original, &allocation, &requirement));
    VmaAllocationInfo overlapping = allocation;
    overlapping.deviceMemory = original.pool_memory;
    assert(!native_placement_independent(&original, &overlapping, &requirement));
    overlapping.offset = span;
    assert(native_placement_independent(&original, &overlapping, &requirement));
    ++overlapping.offset;
    assert(!native_placement_independent(&original, &overlapping, &requirement));

    const VkNativePlacement placement = {.original = original, .memory = allocation.deviceMemory,
        .offset = allocation.offset, .size = requirement.size, .alignment = requirement.alignment};
    const VkImage image = 20, successor = 21;
    const VkTexImage image_layout = {.image = image, .addr = base + offset, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .type = VK_IMAGE_TYPE_2D, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .usage = VK_IMAGE_USAGE_STORAGE_BIT,
        .width = 2580, .height = 1080, .levels = 1, .layers = 1, .samples = 1};
    Tex cached = {.pub = image_layout, .t = texture, .alloc = (void *)3, .native_placement = placement};
    vk_native_image_place(image, &placement);
    current_fence = 12;
    tslots[0].t = texture;
    tslots[0].ce = &cached;
    assert(vk_texture_binding_receipt_locked(0, image, NULL));
    uint64_t registration, serial, batch;
    VkNativeImageHold *older = vk_texture_native_use_locked(0, image, &registration, &serial, &batch, NULL);
    assert(older && serial == texture.serial && batch);
    vk_texture_native_clear(&texture, image, 12, (RcRegistryPosition){12, 2});
    const VkNativeImageIssue writer = {.position = {12, 6}, .fence = 12, .batch = batch, .view = 22};
    VkNativeImageFact fact;
    assert(vk_native_image_fact(older, &fact, &writer) && fact.producer_clear.position.ordinal == 2);
    vk_native_image_effect(image, writer.position);
    assert(vk_native_image_fact(older, &fact, NULL) && fact.producer_clear.batch == batch);
    VPage alias_page = {.phys = &physical[0], .off = offset & ~(NVN_VPOOL_PAGE - 1)};
    const uint64_t alias_address = base + span + NVN_VPOOL_PAGE;
    PoolRec alias = {.kind = POOL_VIRT, .lo = alias_address, .size = NVN_VPOOL_PAGE, .flags = 0x221,
        .pt = &alias_page, .npages = 1};
    const pidx_ent alias_entry = {.lo = alias.lo, .hi = alias.lo + alias.size, .key = &alias, .buf = &alias};
    assert(pidx_insert(&pool_index, &alias_entry));
    VkNativeEffectSet empty = {.topology = vk_native_effect_topology()};
    VkNativeEffectSet author = empty, foreign = empty, other = empty, duplicate = empty;
    vk_native_effect_note(&author, base + offset, size, image, 2);
    vk_native_effect_note(&foreign, alias_address + offset % NVN_VPOOL_PAGE + 4, 4, 0, 0);
    alias_page.phys = &physical[1];
    vk_native_effect_note(&other, alias_address + offset % NVN_VPOOL_PAGE + 4, 4, 0, 0);
    alias_page.phys = &physical[0];
    vk_native_effect_note(&duplicate, base + offset, size, image, 3);
    assert(author.count == 1 && rc_range_equal(author.extents[0].range, original.interval.range));
    assert(foreign.count == 1 && foreign.extents[0].range.offset == offset + 4 &&
           foreign.extents[0].range.backing == original.interval.range.backing);
    assert(other.count == 1 && other.extents[0].range.backing != original.interval.range.backing);
    vk_native_effect_begin(12);
    const RcRegistryPosition before = {12, 1}, rejected = {12, 5}, written = {12, 7}, read_after = {12, 11}, future = {12, 13};
    const RcRegistryPosition initialized = {12, 3};
    vk_native_effect_publish(before, &foreign);
    vk_native_effect_publish(rejected, &other);
    vk_native_effect_publish(written, &author);
    vk_native_effect_publish((RcRegistryPosition){12, 9}, &empty);
    vk_native_effect_publish(read_after, &empty);
    vk_native_effect_publish(future, &foreign);
    assert(vk_native_effect_check(original.interval.range, initialized, written, written, image, 2) == VK_NATIVE_EFFECT_READY);
    assert(vk_native_image_publish_content(older, &writer, &image_layout, texture.serial, 2));
    assert(vk_texture_native_content_active_locked(12));
    view_t selected_view;
    int has_view;
    VkNativeEffectResult status;
    VkNativeImageFact authority;
    const RcRegistryPosition reader = {12, 10};
    assert(vk_texture_native_content_select_locked(0, reader, 12, &authority, &selected_view, &has_view, &status));
    assert(authority.content_image.image == image && authority.producer_clear.position.ordinal == 2);

    vk_native_effect_publish(rejected, &foreign);
    assert(!vk_texture_native_content_select_locked(0, reader, 12, &authority, &selected_view, &has_view, &status));
    assert(status == VK_NATIVE_EFFECT_CONFLICT);
    vk_native_effect_publish(rejected, &empty);
    vk_native_effect_publish((RcRegistryPosition){12, 9}, &foreign);
    assert(!vk_texture_native_content_select_locked(0, reader, 12, &authority, &selected_view, &has_view, &status));
    assert(status == VK_NATIVE_EFFECT_CONFLICT);
    vk_native_effect_publish((RcRegistryPosition){12, 9}, &empty);
    vk_native_effect_publish(written, &duplicate);
    assert(vk_native_effect_check(original.interval.range, initialized, written, written, image, 2) == VK_NATIVE_EFFECT_CONFLICT);
    vk_native_effect_publish(written, &author);
    vk_native_effect_unordered(reader);
    assert(!vk_texture_native_content_select_locked(0, reader, 12, &authority, &selected_view, &has_view, &status));
    assert(status == VK_NATIVE_EFFECT_UNKNOWN);
    vk_native_effect_publish(read_after, &empty);
    sealed_through = 9;
    assert(vk_native_effect_check(original.interval.range, initialized, read_after, written, image, 2) == VK_NATIVE_EFFECT_UNSEALED);
    sealed_through = UINT64_MAX;
    vk_native_effect_begin(12);
    assert(vk_native_effect_check(original.interval.range, initialized, read_after, written, image, 2) == VK_NATIVE_EFFECT_UNSEALED);
    assert(pidx_remove(&pool_index, &alias, NULL));

    // Changing an unrelated page leaves the exact selected interval current.
    const nvn_mapping_t unrelated = {.physical_pool = (const NVNmemoryPool *)&physical_key[1], .size = NVN_VPOOL_PAGE};
    assert(guest_map(&virtual_key, 1, &unrelated));
    assert(vk_native_mapping_capture(&texture, &selected) && vk_native_mapping_equal(&original, &selected));
    assert(vk_texture_binding_receipt_locked(0, image, NULL));
    // Identical guest and backing offsets still publish a new mapping incarnation.
    assert(guest_map(&virtual_key, 1, &first));
    assert(vk_native_mapping_capture(&texture, &selected) && !vk_native_mapping_equal(&original, &selected));
    assert(selected.interval.range.backing == original.interval.range.backing);
    assert(!vk_texture_binding_receipt_locked(0, image, NULL));
    VkNativeMappingQualification refused = {0};
    assert(!vk_texture_native_use_locked(0, image, &registration, &serial, &batch, &refused));
    assert(refused.result == VK_NATIVE_MAP_CHANGED && refused.owner && refused.pool == &virtual_key && refused.flags == 0x2a1);
    assert(vk_native_image_fact(older, &fact, NULL) && vk_native_mapping_equal(&original, &fact.placement.original));
    assert(fact.producer.view == 22 && fact.producer_clear.position.ordinal == 2);

    nvn_mapping_t replace = {.physical_pool = (const NVNmemoryPool *)&physical_key[1], .size = span};
    assert(guest_map(&virtual_key, 1, &replace));
    assert(vk_native_mapping_capture(&texture, &selected) && selected.interval.range.backing != original.interval.range.backing);
    assert(!vk_texture_binding_receipt_locked(0, image, NULL));
    VkNativePlacement second = placement;
    second.original = selected;
    vk_native_image_place(successor, &second);
    cached.native_placement = second;
    cached.pub.image = successor;
    assert(vk_texture_binding_receipt_locked(0, successor, NULL));
    VkNativeImageHold *new_owner = vk_texture_native_use_locked(0, successor, &registration, &serial, &batch, NULL);
    assert(new_owner && new_owner != older && older->uses && new_owner->uses);
    assert(vk_native_image_fact(new_owner, &fact, NULL) && !fact.producer.batch && !fact.guest_clear.batch);
    vk_texture_native_clear(&texture, successor, 12, (RcRegistryPosition){12, 8});
    vk_native_image_effect(successor, (RcRegistryPosition){12, 10});
    VkNativeImageIssue later = {.position = {12, 12}, .fence = 12, .batch = batch, .view = 23};
    assert(vk_native_image_fact(new_owner, &fact, &later) && !fact.producer_clear.batch);
    vk_texture_uses_cancel(12);
    assert(!vk_native_image_busy(image) && !vk_native_image_busy(successor));
    assert(!vk_texture_native_content_active_locked(12));
    assert(!vk_texture_native_content_select_locked(0, reader, 12, &authority, &selected_view, &has_view, &status));
    new_owner = vk_texture_native_use_locked(0, successor, &registration, &serial, &batch, NULL);
    assert(new_owner && batch != later.batch);
    later.batch = batch;
    assert(vk_native_image_fact(new_owner, &fact, &later) && !fact.producer_clear.batch);
    vk_texture_uses_cancel(12);

    const nvn_mapping_t unmap = {.size = span};
    assert(guest_map(&virtual_key, 1, &unmap));
    assert(!vk_texture_binding_receipt_locked(0, successor, NULL));
    cached.native_placement = (VkNativePlacement){0};
    assert(vk_texture_binding_receipt_locked(0, successor, NULL)); // compatibility image created in the hole
    assert(guest_map(&virtual_key, 1, &replace));
    assert(!vk_texture_binding_receipt_locked(0, successor, NULL));
    tslots[0].ce = NULL;

    // Pool object address reuse is independent of virtual interval remapping.
    placement_pool_close(&window);
    next_object_serial = 200;
    assert(placement_pool_open(&window) && guest_map(&virtual_key, 1, &replace));
    assert(!vk_native_mapping_capture(&texture, &selected));
    texture.serial = 201;
    assert(vk_native_mapping_capture(&texture, &selected) && selected.window != original.window);
    const uint64_t split = 0x4000000;
    nvn_mapping_t pieces[2] = {replace, replace};
    pieces[0].size = split;
    pieces[1].virtual_offset = pieces[1].physical_offset = split;
    pieces[1].size = span - split;
    assert(guest_map(&virtual_key, 2, pieces));
    assert(vk_native_mapping_probe(&texture, &selected) == VK_NATIVE_MAP_SPAN);
    assert(guest_map(&virtual_key, 1, &replace) && vk_native_mapping_capture(&texture, &selected));
    nvn_mapping_t hole = {.virtual_offset = offset & ~(NVN_VPOOL_PAGE - 1), .size = NVN_VPOOL_PAGE};
    assert(guest_map(&virtual_key, 1, &hole));
    assert(vk_native_mapping_probe(&texture, &selected) == VK_NATIVE_MAP_HOLE);
    placement_pool_close(&physical[1]);
    placement_pool_close(&physical[0]);
    placement_pool_close(&window);
    assert(rc_backing_store_destroy(placement_topology) == RC_BACKING_OK);
    free(window.pt);
    free(pool_index.e);
    free(pool_index.maxhi);
    pool_index = (pidx){0};
    placement_topology = NULL;
    free(native_image_detach(image));
    free(native_image_detach(successor));
    puts("Exact virtual placement rejects invalid ranges, protection/handle mismatch, remap ABA and crossed clear boundaries.");
    puts("Native plane admission follows a sealed canonical clear and writer, selects the held owner, and rejects actual alias, open-prefix and unknown-output cuts.");
}

static void test_guest_transactions(void) {
    const uint64_t base = UINT64_C(0x8000000000), size = 4 * NVN_VPOOL_PAGE;
    pool_t virtual_key = {.magic = NVN_POOL_MAGIC, .mem = (void *)(uintptr_t)base, .size = size, .flags = 0x2a1};
    pool_t keys[2] = {{.magic = NVN_POOL_MAGIC, .size = size, .flags = 0x18c},
                     {.magic = NVN_POOL_MAGIC, .size = size, .flags = 0x18c}};
    PoolRec physical[2] = {{.key = &keys[0], .kind = POOL_PHYS, .flags = 0x18c, .size = size, .alloc = (void *)1},
                           {.key = &keys[1], .kind = POOL_PHYS, .flags = 0x18c, .size = size, .alloc = (void *)2}};
    VPage pages[4] = {0};
    PoolRec window = {.key = &virtual_key, .kind = POOL_VIRT, .lo = base, .size = size, .flags = 0x2a1, .pt = pages};
    placement_topology = rc_backing_store_create((RcBackingConfig){2, 1, 3, 1, 1});
    assert(placement_topology && placement_pool_open(&window));
    for (int i = 0; i < 2; ++i) {
        assert(placement_pool_open(&physical[i]));
        phys_list[i] = &physical[i];
    }
    const pidx_ent entry = {.lo = base, .hi = base + size, .key = &virtual_key, .buf = &window};
    assert(pidx_insert(&pool_index, &entry));
    const nvn_mapping_t original = {.physical_pool = (const NVNmemoryPool *)&keys[0], .size = size};
    assert(guest_map(&virtual_key, 1, &original));
    const tex_t texture = {.pool = &virtual_key, .mem = virtual_key.mem, .pool_flags = 0x2a1, .L.size = size,
                           .serial = next_object_serial + 1};
    VkNativeMapping before, after;
    assert(vk_native_mapping_capture(&texture, &before));
    uint64_t generation = pool_gen, gpa = gpa_publications;
    unsigned motion = forgot_motion;
    nvn_mapping_t requests[3] = {original, original, original};
    requests[0].physical_pool = (const NVNmemoryPool *)&keys[1];
    requests[1].size = requests[2].size = NVN_VPOOL_PAGE;
    requests[1].virtual_offset = requests[1].physical_offset = NVN_VPOOL_PAGE;
    requests[2].virtual_offset = requests[2].physical_offset = 3 * NVN_VPOOL_PAGE;
    assert(!guest_map(&virtual_key, 3, requests)); // four resulting intervals exceed this test store
    assert(pool_gen == generation && forgot_motion == motion && gpa_publications == gpa);
    assert(vk_native_mapping_capture(&texture, &after) && vk_native_mapping_equal(&before, &after));
    for (uint64_t i = 0; i < 4; ++i) assert(pages[i].phys == &physical[0] && pages[i].off == i * NVN_VPOOL_PAGE);
    assert(guest_map(&virtual_key, 2, requests)); // second request wins precisely on its overlap
    assert(pages[0].phys == &physical[1] && pages[1].phys == &physical[0] && pages[2].phys == &physical[1]);
    assert(vk_native_mapping_probe(&texture, &after) == VK_NATIVE_MAP_SPAN);
    requests[1] = original;
    assert(guest_map(&virtual_key, 2, requests)); // same interval appears twice, last publisher wins
    assert(vk_native_mapping_capture(&texture, &after) && after.interval.range.backing == before.interval.range.backing &&
           !vk_native_mapping_equal(&before, &after));
    placement_pool_close(&window);
    for (int i = 0; i < 2; ++i) placement_pool_close(&physical[i]);
    assert(rc_backing_store_destroy(placement_topology) == RC_BACKING_OK);
    placement_topology = NULL;
    free(pool_index.e);
    free(pool_index.maxhi);
}

static void test_live_guest_pool_replacement(void) {
    const uint64_t base = UINT64_C(0x8000000000), size = NVN_VPOOL_PAGE;
    pool_t live = {.magic = NVN_POOL_MAGIC, .mem = (void *)(uintptr_t)base, .size = size, .flags = 0x2a1, .span = size};
    pool_publish(&live, &live);
    const pool_builder_t builder = {.size = size * 2, .flags = 0x2a1};
    const unsigned motion = forgot_motion;
    next_guest_window = base + size;
    backend_refuse = 1;
    Cpu c = {{(uintptr_t)&live, (uintptr_t)&builder}};
    nvnMemoryPoolInitialize(&c);
    assert(!c.x[0] && (uintptr_t)live.mem == base && live.size == size && live.magic == NVN_POOL_MAGIC);
    assert((uintptr_t)backend_old == base && (uintptr_t)backend_staged == next_guest_window);
    assert(released_window == next_guest_window && forgot_motion == motion && pidx_find(&guest_pool_index, base, 1));
    assert(nvn_pool_setup_for(&live) == &live);
    backend_refuse = 0;
    c = (Cpu){{(uintptr_t)&live, (uintptr_t)&builder}};
    nvnMemoryPoolInitialize(&c);
    assert(c.x[0] == 1 && live.size == size * 2 && (uintptr_t)live.mem == next_guest_window);
    assert(released_window == base && forgot_motion == motion + 1 && !pidx_find(&guest_pool_index, base, 1));
    assert(pidx_find(&guest_pool_index, next_guest_window, 1)->key == &live);
    free(guest_pool_index.e);
    free(guest_pool_index.maxhi);
    puts("Guest pool calls preserve the live object and native page mapping on refusal, and publish overlap or duplicate requests in order.");
}

int main(void) {
    test_retirement();
    test_virtual_placement();
    test_guest_transactions();
    test_live_guest_pool_replacement();
}
