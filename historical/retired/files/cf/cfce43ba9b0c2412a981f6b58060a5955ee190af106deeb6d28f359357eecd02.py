"""Exercise exact present sources and native destruction using the production ownership adapters."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
from bind_recipe_check import function as extract_function


def read(name):
    return (ROOT / 'runtime' / name).read_text()


def section(source, start, end):
    offset = source.index(start)
    return source[offset:source.index(end, offset)]


def function(source, name):
    match = re.search(r'^[A-Za-z_][^;\n]*\b' + name + r'\([^;{}]*\)\s*\{', source, re.M)
    if match is None:
        raise RuntimeError('Missing production definition of ' + name)
    return extract_function(source[match.start():], name)


def functions(source, *names):
    return '\n'.join(function(source, name) for name in names)


def fixture():
    tex, uses, content = (read(name) for name in ('vk_texture.c', 'vk_texture_uses.h', 'vk_texture_content.h'))
    mem, hdr, nvn = (read(name) for name in ('vk_memory.c', 'vk_hdr.c', 'nvn_api_cmd.c'))
    return r'''
#include <assert.h>
#include <stdio.h>
#include "resource_core_backing.h"
#include "resource_core_vma.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "nvn_pool_index.h"
#include "vk_rec.h"

#define HANDLE(type, value) ((type)(uintptr_t)(value))
typedef int PlatMutex;
#define PLAT_MUTEX_INIT 0
static int tex_lock, cmd_lock, cmd_once, pool_lock;
static void plat_mutex_lock(int *m) { assert(!*m); *m = 1; }
static void plat_mutex_unlock(int *m) { assert(*m); *m = 0; }
#define plat_mutex_lock_shared plat_mutex_lock
#define plat_mutex_unlock_shared plat_mutex_unlock
#define plat_rmutex_lock plat_mutex_lock
#define plat_rmutex_unlock plat_mutex_unlock
static void lock(void) { plat_mutex_lock(&tex_lock); }
static void unlock(void) { plat_mutex_unlock(&tex_lock); }

''' + section(tex, 'typedef struct { uint32_t flags, type, format', '\n') + r'''

#include "vk_texture_material.h"
typedef struct Tex {
    VkTexImage pub;
    tex_t t;
    struct Tex *next_at;
    VmaAllocation alloc;
    MemBackingCapture *image_host_backing;
    int pin_owned, pin_detached, bound_to, source_canonical, source_blocked;
} Tex;
static nvn_hmap by_addr = {.klen = sizeof(uint64_t)};
static Tex *current;
static int tex_deferred;
static unsigned lookup_calls, fresh_calls, pin_dropped, driver_binds, budget_progress;
static unsigned image_destroys, raw_destroys, memory_frees, buffer_destroys, retire_requests;
static uintptr_t last_destroyed;
static int hdr_wanted, hdr_active, vk_hdr_track;
static VkCtx ctx;
VkCtx *vk_ctx(void) { return &ctx; }
int vk_hdr_wanted(void) { return hdr_wanted; }
int vk_hdr_active(void) { return hdr_active; }
int vk_hdr_native(void) { return 0; }
void rt_log(const char *fmt, ...) { (void)fmt; }
void rt_fatal(const char *fmt, ...) { fputs(fmt, stderr); abort(); }
int mem_backing_current(const MemBackingCapture *backing) { (void)backing; return 1; }
static void destroy_tex(Tex *e) { (void)e; abort(); }
static void touch(Tex *e) { assert(tex_lock && e); }
static Tex *entry_of(const tex_t *t) { assert(tex_lock && t->mem); lookup_calls++; return current; }
static void make_fresh(Tex *e) { assert(tex_lock && e); fresh_calls++; }
static int source_permission_current(Tex *e) { (void)e; abort(); }
void resource_core_budget_progress(void) { assert(!tex_lock && !cmd_lock); budget_progress++; }
''' + section(uses, 'enum { TEXTURE_USE_BUCKETS', 'static TextureUseNode *texture_use_find') + functions(
        uses, 'texture_use_retain_instance', 'texture_use_unlink'
    ) + section(nvn, 'typedef struct {\n    tex_t t;', 'static const tex_t *tex_pin(') + functions(
        nvn, 'pin_ref', 'nvn_texture_pin_retain_attachment', 'nvn_texture_pin_release'
    ) + section(hdr, 'static PlatMutex rec_lock', 'void vk_hdr_set_active') + functions(
        hdr, 'vk_hdr_present_source_locked', 'vk_hdr_image_gone'
    ) + r'''
int vk_exec_image_gone(VkImage image) { assert(tex_lock); vk_hdr_image_gone(image); return 0; }

// Supply one selectable native pool placement. Its refcount and destruction stay production-owned.
typedef struct PoolRec {
    unsigned native_refs;
    int kind;
    VkBuffer buf, mbuf;
    VmaAllocation alloc, malloc_, salloc;
    VkDeviceMemory mem;
    RcBackingId backing;
    MemBackingCapture *host_backing;
} PoolRec;
enum {POOL_PHYS = 1, POOL_VIRT};
static RcBackingStore *pool_backings;
static pidx pool_index;
static VkMemSpan placement;
static int pool_device_span(PoolRec *r, uint64_t addr, uint64_t size, VkMemSpan *out, PoolRec **provider) {
    assert(pool_lock && addr == 0x6000 && size == 256);
    *provider = r;
    *out = placement;
    return 1;
}
RcBackingResult rc_backing_reclaim(RcBackingStore *s, RcBackingId b, uintptr_t *p) {
    (void)s; (void)b; (void)p; abort();
}
static void shadow_metadata_destroy(PoolRec *p) { assert(!p->native_refs); }
static void pool_authority_end(PoolRec *p) { assert(!p->native_refs); }
void mem_backing_release(MemBackingCapture **p) { assert(!*p); }
VKAPI_ATTR void VKAPI_CALL vkDestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) {
    assert(!cmd_lock && d == ctx.device && b == placement.buffer && !a);
    assert(last_destroyed == 303 && !buffer_destroys++);
}
VKAPI_ATTR void VKAPI_CALL vkFreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    (void)d; (void)m; (void)a; abort();
}
VkResult vmaBindImageMemory2(VmaAllocator v, VmaAllocation a, VkDeviceSize offset, VkImage image, const void *next) {
    assert(!cmd_lock && v == ctx.vma && a == placement.alloc && offset == placement.alloc_offset && !next);
    assert(image == HANDLE(VkImage, 303));
    driver_binds++;
    return VK_SUCCESS;
}
void resource_core_vma_destroy_buffer(VmaAllocator a, VkBuffer b, VmaAllocation alloc) {
    (void)a; (void)b; (void)alloc; abort();
}
void resource_core_vma_free_memory(VmaAllocator a, VmaAllocation alloc) {
    assert(!cmd_lock && a == ctx.vma && alloc == placement.alloc && buffer_destroys == 1);
    assert(last_destroyed == 303 && !memory_frees++);
}
VKAPI_ATTR void VKAPI_CALL vkDestroyImage(VkDevice d, VkImage image, const VkAllocationCallbacks *a) {
    assert(!cmd_lock && d == ctx.device && image == HANDLE(VkImage, 303) && !a);
    assert(!memory_frees && !buffer_destroys && !raw_destroys++);
    last_destroyed = (uintptr_t)image;
}
VKAPI_ATTR void VKAPI_CALL vkDestroyImageView(VkDevice d, VkImageView image, const VkAllocationCallbacks *a) {
    (void)d; (void)image; (void)a; abort();
}
static unsigned allocation_states[8];
static unsigned allocation_slot(VmaAllocation allocation) {
    uintptr_t index = (uintptr_t)allocation - 200;
    assert(index < sizeof allocation_states / sizeof *allocation_states);
    return (unsigned)index;
}
RcAdmissionStatus resource_core_vma_retire(VmaAllocation a) {
    assert(!cmd_lock && !allocation_states[allocation_slot(a)]++);
    retire_requests++;
    return RC_ADMISSION_OK;
}
void resource_core_vma_destroy_image(VmaAllocator a, VkImage image, VmaAllocation allocation) {
    assert(!cmd_lock && a == ctx.vma && image);
    assert(allocation_states[allocation_slot(allocation)]++ == 1);
    image_destroys++;
    last_destroyed = (uintptr_t)image;
}
static uint64_t done_seq, next_seq = 17, tl_noted, scene_done;
static int ndead, cap_dead, npwait, open_active;
static struct {uint64_t seq;} open_b;
static void cmd_init(void *p) { (void)p; }
static void plat_once(int *once, void (*f)(void *), void *p) { if (!*once) { *once = 1; f(p); } }
int rt_knob(const char *name, const char *value) { (void)name; (void)value; return 1; }
uint64_t vk_exec_recording_fence(void) { return 0; }
uint64_t vk_sync_issued(void) { return 39; }
uint64_t vk_sync_fence_done(void) { return scene_done; }
void rec_check_handle(int k, uint64_t h, int destroy, uint64_t tl, uint64_t done) {
    assert(cmd_lock && k == REC_IMAGE && h && tl == 40);
    if (destroy) assert(done >= tl);
}
VKAPI_ATTR VkResult VKAPI_CALL vkGetSemaphoreCounterValue(VkDevice d, VkSemaphore sem, uint64_t *out) {
    assert(cmd_lock && d == ctx.device && sem == ctx.timeline);
    *out = scene_done;
    return VK_SUCCESS;
}
static void retire(VkCtx *c, int wait) { assert(cmd_lock && c == &ctx && !wait); }
static void pool_wait_collect(uint64_t timeline) { (void)timeline; abort(); }
''' + section(mem, 'enum { DEAD_IMAGE =', 'static PlatRMutex cmd_lock;') + r'''
static Dead *dead;
static nvn_hmap image_holds = {.klen = sizeof(VkImage)};
static uint32_t image_readers;
''' + functions(
        mem, 'grow', 'pool_native_acquire', 'destroy_rec', 'pool_image_alias_acquire',
        'image_hold_find_or_add', 'vk_mem_bind_image_alias', 'vk_mem_image_hold', 'vk_mem_image_held',
        'vk_mem_image_release', 'destroy_dead', 'collect_locked_out', 'defer_notify', 'defer',
        'vk_defer_image_reclaim', 'vk_defer_image_notify', 'vk_mem_collect'
    ) + function(content, 'content_defer_instance') + section(
        tex, 'static Tex *texture_get_locked(', 'static void tex_image_prepare(const Tex *e, uint64_t size) {'
    ) + r'''

static tex_t guest = {.mem = HANDLE(uint8_t *, 0x1000), .serial = 7};
static Tex image(uintptr_t handle, uintptr_t allocation, uint64_t address) {
    return (Tex){.pub = {.image = HANDLE(VkImage, handle), .addr = address, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                        .format = VK_FORMAT_R8G8B8A8_UNORM, .width = 640, .height = 360},
                 .alloc = HANDLE(VmaAllocation, allocation)};
}
static VkTexturePresentSource *capture(const tex_t *texture, VkImage expected) {
    VkTexImage selected = {0};
    VkTexturePresentSource *source = vk_texture_present_capture(texture, &selected);
    assert(source && selected.image == expected && selected.width == 640 && selected.height == 360);
    assert(!tex_lock && !cmd_lock && !rec_lock && !pin_lock);
    return source;
}
static void deferred(Tex *owner, uint64_t bytes) {
    lock();
    vk_exec_image_gone(owner->pub.image);
    vk_defer_image_reclaim(owner->pub.image, owner->alloc, bytes);
    unlock();
}

static void capture_raw(void) {
    Tex owner = image(301, 201, 0x1000);
    current = &owner;
    VkTexturePresentSource *a = capture(&guest, owner.pub.image);
    VkTexturePresentSource *b = capture(&guest, owner.pub.image);
    assert(a->raw == b->raw && !a->pin && a->raw->readers == 2 && vk_mem_image_held(owner.pub.image));
    deferred(&owner, 101);
    assert(ndead == 1 && dead->image_hold == a->raw && a->raw->detached && !image_holds.n);
    assert(vk_mem_reclaim_pending() == 101 && retire_requests == 1);
    done_seq = next_seq;
    scene_done = 40;
    vk_mem_collect();
    assert(ndead == 1 && !image_destroys && vk_mem_reclaim_pending() == 101);
    vk_texture_present_release(b);
    assert(!budget_progress && a->raw->readers == 1);
    vk_mem_collect();
    assert(ndead == 1 && !image_destroys);
    vk_texture_present_release(a);
    assert(budget_progress == 1 && !image_readers);
    vk_mem_collect();
    vk_mem_collect();
    assert(!ndead && !vk_mem_reclaim_pending() && image_destroys == 1 && last_destroyed == 301);
}

static void capture_alias(void) {
    PoolRec *pool = calloc(1, sizeof *pool);
    assert(pool);
    placement = (VkMemSpan){.buffer = HANDLE(VkBuffer, 800), .alloc = HANDLE(VmaAllocation, 900), .alloc_offset = 64};
    *pool = (PoolRec){.native_refs = 1, .kind = POOL_PHYS, .buf = placement.buffer, .alloc = placement.alloc};
    assert(pidx_insert(&pool_index, &(pidx_ent){.lo = 0x6000, .hi = 0x7000, .buf = pool}));
    Tex owner = image(303, 0, 0x6000);
    owner.bound_to = 1;
    current = &owner;
    VkMemSpan stale = placement;
    stale.alloc_offset++;
    assert(!vk_mem_bind_image_alias(owner.pub.image, 0x6000, 256, &stale));
    assert(!driver_binds && pool->native_refs == 1);
    assert(vk_mem_bind_image_alias(owner.pub.image, 0x6000, 256, &placement));
    assert(driver_binds == 1 && pool->native_refs == 2);
    VkTexturePresentSource *source = capture(&guest, owner.pub.image);
    assert(source->raw->pool == pool && source->raw->readers == 1);
    pool_index.n = 0;
    destroy_rec(&ctx, pool);
    assert(pool->native_refs == 1 && !memory_frees && !buffer_destroys);
    unsigned retires = retire_requests;
    deferred(&owner, 1000);
    vk_mem_collect();
    assert(ndead == 1 && !raw_destroys && !buffer_destroys && !memory_frees && !vk_mem_reclaim_pending());
    assert(retire_requests == retires);
    vk_texture_present_release(source);
    vk_mem_collect();
    vk_mem_collect();
    assert(raw_destroys == 1 && buffer_destroys == 1 && memory_frees == 1 && !ndead && !image_readers);
    assert(retire_requests == retires);
}

static void capture_material(void) {
    Tex owner = image(302, 0, 0x1000);
    TextureMaterialLedger ledger = {0};
    TextureMaterial material;
    current = &owner;
    texture_material_init(&material, &ledger, owner.pub.image, HANDLE(VmaAllocation, 202), &(ImgKey){0}, 121, 1);
    material.ready = material.reclaim = 1;
    TextureMaterialInstance *instance = material.resident.instance;
    content_use_image_add(instance);
    VkTexturePresentSource *a = capture(&guest, owner.pub.image);
    assert(a->material.use.instance == instance && !a->raw && texture_uses.nodes == 1);
    assert(rc_lifetime_recovery_set(&material.lifetime, material.lifetime.id, RC_LIFETIME_RECOVERY_IMMUTABLE) ==
           RC_LIFETIME_OK);
    assert(texture_material_take_residency(&material).instance == instance && instance->queued);
    assert(content_use_image_find(owner.pub.image) == instance && !material.resident.instance);
    VkTexturePresentSource *b = capture(&guest, owner.pub.image);
    assert(b->material.use.instance == instance && instance->lifetime.captures == 2);
    assert(instance->use_head == &b->material && b->material.instance_next == &a->material);
    unsigned retires = retire_requests, progress = budget_progress;
    vk_texture_present_release(a);
    assert(instance->use_head == &b->material && !b->material.instance_next && !b->material.instance_prev);
    assert(instance->lifetime.captures == 1 && !ndead && budget_progress == progress);
    vk_texture_present_release(b);
    assert(!texture_uses.nodes && !instance->use_head && !content_use_image_find(owner.pub.image));
    assert(retire_requests == retires + 1 && budget_progress == progress + 1 && ndead == 1);
    assert(vk_mem_reclaim_pending() == 121 && ledger.backend_accounted_bytes == 121 && !instance->destroyed);
    vk_mem_collect();
    vk_mem_collect();
    assert(!ndead && !vk_mem_reclaim_pending() && instance->destroyed && last_destroyed == 302);
    texture_material_instance_reap(instance);
    assert(!ledger.backend_accounted_bytes && !ledger.pending_instances);
}

static void drop_pin_owner(void *arg) {
    Tex *owner = arg;
    pin_dropped++;
    deferred(owner, 0);
}
static void capture_pinned(void) {
    Tex old = image(304, 204, 0x1000), replacement = image(305, 205, 0x1000);
    current = &replacement;
    old.t = guest;
    old.pin_owned = old.pin_detached = 1;
    pin_t pin = {.t = guest};
    nvn_hm_put(&pins, &guest.serial, &pin);
    assert(nvn_texture_pin_attach(&pin.t, &old, drop_pin_owner));
    assert(!nvn_texture_pin_retain_attachment(guest.serial, &replacement));
    unsigned looked_up = lookup_calls, refreshed = fresh_calls;
    VkTexturePresentSource *source = capture(&pin.t, old.pub.image);
    assert(source->pin == &pin.t && source->raw->image == old.pub.image && pin.refs == 1);
    assert(lookup_calls == looked_up && fresh_calls == refreshed && !vk_mem_image_held(replacement.pub.image));
    vk_texture_present_release(source);
    assert(!pin.refs && !pin_dropped && !image_holds.n && !ndead);
    nvn_texture_pin_attachments_clear();
    assert(pin_dropped == 1 && ndead == 1);
    vk_mem_collect();
    assert(last_destroyed == 304 && !ndead);
    nvn_hm_del(&pins, &guest.serial);
    // The exact owner is mandatory, even when an unrelated current image has the same backing address.
    current = &old;
    VkTexImage untouched = {.image = replacement.pub.image};
    assert(!vk_texture_present_capture(&guest, &untouched) && untouched.image == replacement.pub.image);
}

static void repeated_hdr_source(void) {
    Tex window = image(306, 206, 0x1000), picture = image(307, 207, 0x2000);
    picture.pub.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    current = &window;
    hdr_wanted = hdr_active = 1;
    // The old receipt points to the same guest address and a different native incarnation.
    nvn_hm_put(&by_addr, &picture.pub.addr, &picture);
    recs[0] = (typeof(recs[0])){.win = window.pub.image, .src = HANDLE(VkImage, 501),
                              .fmt = picture.pub.format, .addr = picture.pub.addr};
    nrecs = 1;
    VkTexturePresentSource *fallback = capture(&guest, window.pub.image);
    assert(fallback->raw->image == window.pub.image && !vk_mem_image_held(picture.pub.image));
    vk_texture_present_release(fallback);
    recs[0].src = picture.pub.image;
    VkTexImage selected = {0};
    VkTexturePresentSource *float_source = vk_texture_present_capture(&guest, &selected);
    assert(float_source && selected.image == picture.pub.image && selected.addr == picture.pub.addr);
    assert(selected.format == picture.pub.format && float_source->raw->image == picture.pub.image);
    assert(!vk_mem_image_held(window.pub.image) && recs[0].src == picture.pub.image);
    // Another present of the same picture forks the existing physical ownership.
    VkTexturePresentSource *repeat = capture(&guest, picture.pub.image);
    assert(repeat->raw == float_source->raw && repeat->raw->readers == 2);
    deferred(&picture, 0);
    assert(!recs[0].src && ndead == 1);
    fallback = capture(&guest, window.pub.image);
    vk_texture_present_release(fallback);
    vk_texture_present_release(float_source);
    vk_mem_collect();
    assert(ndead == 1);
    vk_texture_present_release(repeat);
    vk_mem_collect();
    assert(!ndead && last_destroyed == 307 && !image_readers);
}

static void capture_exact_depth(void) {
    Tex owner = image(308, 200, 0x3000);
    owner.pub.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    owner.pub.format = VK_FORMAT_D32_SFLOAT;
    const VkImage original = owner.pub.image, replacement = HANDLE(VkImage, 309);
    assert(!vk_texture_present_retain_image(NULL, original));
    assert(!vk_texture_present_retain_image(&owner.pub, VK_NULL_HANDLE));
    assert(!vk_texture_present_retain_image(&owner.pub, replacement) && !image_holds.n);
    VkTexturePresentSource *source = vk_texture_present_retain_image(&owner.pub, original);
    assert(source && source->raw && source->raw->image == original && source->raw->readers == 1);
    unsigned destroys = image_destroys;
    deferred(&owner, 2048);
    owner.pub.image = replacement;
    assert(!vk_texture_present_retain_image(&owner.pub, original) && !vk_mem_image_held(replacement));
    vk_mem_collect();
    assert(ndead == 1 && dead->image_hold == source->raw && source->raw->detached);
    assert(image_destroys == destroys && vk_mem_reclaim_pending() == 2048);
    vk_texture_present_release(source);
    vk_mem_collect();
    vk_mem_collect();
    assert(!ndead && !vk_mem_reclaim_pending() && !image_readers);
    assert(image_destroys == destroys + 1 && last_destroyed == (uintptr_t)original);
}

int main(void) {
    (void)pins_live;
    (void)pins_freed;
    ctx.timeline = HANDLE(VkSemaphore, 9);
    capture_raw();
    capture_alias();
    capture_material();
    capture_pinned();
    repeated_hdr_source();
    capture_exact_depth();
    assert(!image_holds.n && !cmd_lock && !pool_lock && !pin_lock && !tex_lock && !rec_lock);
    free(pool_index.e); free(pool_index.maxhi);
    free(dead);
    free(image_holds.keys); free(image_holds.vals);
    free(by_addr.keys); free(by_addr.vals);
    free(pins.keys); free(pins.vals); free(pin_q);
    puts("Present source: exact material, pin, raw alias, depth, HDR fallback and physical retirement passed");
    return 0;
}
'''


def main():
    cc = os.environ.get('CC') or shutil.which('clang')
    if not cc:
        raise SystemExit('Clang is required (set CC)')
    toolchain = Path(shutil.which(cc) or cc).resolve()
    vma = Path(os.environ.get('VMA_INCLUDE', toolchain.parent.parent / 'include' / 'vma'))
    env = dict(os.environ, PATH=str(toolchain.parent) + os.pathsep + os.environ.get('PATH', ''))
    with tempfile.TemporaryDirectory(prefix='present-source-') as directory:
        c = Path(directory) / 'check.c'
        exe = Path(directory) / ('check.exe' if os.name == 'nt' else 'check')
        c.write_text(fixture())
        subprocess.run([str(toolchain), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=undefined', '-fsanitize-trap=undefined',
                        '-I' + str(ROOT / 'runtime'), '-I' + str(vma), str(c), '-o', str(exe)],
                       env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)


if __name__ == '__main__':
    main()
