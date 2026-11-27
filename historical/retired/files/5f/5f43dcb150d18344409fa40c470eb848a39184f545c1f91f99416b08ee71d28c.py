"""Exercise WSI receipt ownership against a scripted Vulkan driver on the host."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
from bind_recipe_check import function


def between(source, start, end):
    offset = source.index(start)
    return source[offset:source.index(end, offset)]


def wsi_fixture(source):
    declarations = between(source, 'typedef enum { PRESENT_NATIVE', 'static VkCommandPool g_pool')
    declarations += between(source, 'static VkTexturePresentSource *g_slot_source', 'static int g_capture')
    declarations += between(source, 'typedef enum { FLIP_NONE', 'static void present_require')
    helpers = between(source, 'static void present_require', 'static void sync_barrier')
    selected = '\n'.join(function(source, name) for name in (
        'present_slot_sdk_ready', 'flip_locked', 'free_capture', 'wsi_images', 'drop_swapchain_locked',
        'present_retire_generation', 'create_swapchain', 'vk_present_retire_temporal_inputs',
        'gfx_window_resize', 'gfx_window_release_vk'))
    # Cut out shader and picture recording. The acquire, submit descriptors, results
    # and capture bookkeeping below are still the actual present_image boundaries.
    recording = function(source, 'present_image')
    acquire = recording[:recording.index('    if (g_sc_hdr) vk_hdr_metadata')]
    submit = recording.index('    VkSemaphoreSubmitInfo wait =')
    select, unselect = (line for line in recording.splitlines() if 'vk_dlaa_fg_compose_select(' in line)
    compose = acquire + r'''
    (void)general;
    (void)crop;
    const VkCommandBuffer cb = HANDLE(VkCommandBuffer, 1201);
    const unsigned ng_set = 0, ng_count = 0;
    const int via_ng = 0, ng_fresh = 0, cap = 1;
    const char *menu_shot = NULL;
''' + select + '\n    record_picture();\n' + unselect + '\n' + recording[submit:]
    return r'''
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vk.h"
#include "vk_dlaa.h"
#include "vk_dlssg.h"
#include "vk_fg.h"

enum {FRAMES = 2, MAX_IMAGES = 8, NG_MAX = 3};
#define HANDLE(type, value) ((type)(uintptr_t)(value))
static int g_pl, g_started, g_sc_hdr_wanted;
static volatile int32_t g_dirty, g_sc_blocked;
static uint64_t g_sc_generation;
static VkSwapchainKHR g_sc;
static VkSurfaceKHR g_surface;
static VkCommandPool g_pool;
static VkFence g_fence[FRAMES];
static VkSemaphore g_acquire[FRAMES];
static unsigned g_frame, g_hudless_slot;
static uint64_t g_th_pending[FRAMES];
static VkBuffer g_cap_buf;
static VmaAllocation g_cap_alloc;
static uint8_t *g_cap_ptr;
static VkDeviceSize g_cap_size;
static int g_cap_w, g_cap_h, g_cap_valid;
static struct { VkImageView view; VkImage image; VmaAllocation memory; } g_hudless[FRAMES];
#define g_hl_view (g_hudless[g_hudless_slot].view)
#define g_hl (g_hudless[g_hudless_slot].image)
#define g_hl_mem (g_hudless[g_hudless_slot].memory)
''' + declarations + r'''
enum {ACQUIRE, COMPOSE, SETTLE, FLIP, DRAIN, IDLE, SDK, CREATE, DROP, DROP_RENDER_DONE, CAPTURE};
static unsigned trace[128], ntrace, created, destroyed, frame_slot, acquired_index, resize_width = 800, resize_height = 500;
static unsigned gfx_locked, present_locked, graphics_waited, resets, compose_count, acquire_count, flip_count, settled;
static int minimized, fatal_expected, graphics_submitted, retired;
volatile int32_t vk_lost;
static VkSwapchainKHR acquired_swapchain;
static VkSemaphore acquired_semaphore, graphics_signal;
static VkResult acquire_result, submit_result, display_result, idle_result, sdk_result, capture_result;
static VkCtx test_ctx;
static jmp_buf fatal_return;
static unsigned render_done_drops, sdk_waits, releases;
struct VkTexturePresentSource { int completed, released; };
static VkTexturePresentSource sources[3], *frontend_source;
static unsigned source_releases;
struct VkDlaaFgSizeUse { int consumed, completed, released; };
static VkDlaaFgSizeUse motion[3], *frontend_motion, *selected_motion, *recorded_motion;
static VkDlaaFgSizeUse *motion_fence_owner[FRAMES];
static VkResult motion_fence_status[FRAMES];
static unsigned motion_releases, motion_polls;
static int use_motion, refuse_trylock;

static void mark(unsigned event) { assert(ntrace < sizeof trace / sizeof *trace); trace[ntrace++] = event; }
static void expect(unsigned *position, unsigned event) { assert(*position < ntrace && trace[(*position)++] == event); }
static void check_no_driver_progress(unsigned position) { assert(position == ntrace); }
VkCtx *vk_ctx(void) { return &test_ctx; }
uint64_t kern_now_ns(void) { static uint64_t now; return ++now; }
void rt_log(const char *format, ...) { (void)format; }
void rt_fatal(const char *format, ...) {
    (void)format;
    if (fatal_expected) longjmp(fatal_return, 1);
    abort();
}
void vk_device_lost_check(VkResult r, const char *where) { (void)where; if (r == VK_ERROR_DEVICE_LOST) vk_lost = 1; }
void vk_texture_present_release(VkTexturePresentSource *s) {
    assert(!g_pl && s && s->completed && !s->released);
    s->released = 1;
    source_releases++;
}
void vk_dlaa_fg_compose_select(VkDlaaFgSizeUse *use) {
    assert(g_pl && (!use || !selected_motion));
    selected_motion = use;
}
int vk_dlaa_fg_compose_consumed(const VkDlaaFgSizeUse *use) {
    assert(g_pl && use);
    return use->consumed;
}
void vk_dlaa_fg_release(VkDlaaFgSizeUse *use) {
    if (!use) return;
    assert(!g_pl && !gfx_locked && !present_locked && use->completed && !use->released);
    use->released = 1;
    motion_releases++;
}
static void record_picture(void) {
    // Stand in for the SDK consuming the selected motion image while recording graphics.
    if (selected_motion && use_motion) {
        selected_motion->consumed = 1;
        recorded_motion = selected_motion;
    }
}
void vk_queue_lock(void) { assert(!present_locked && !gfx_locked); gfx_locked = 1; }
void vk_queue_unlock(void) { assert(!present_locked && gfx_locked); gfx_locked = 0; }
void vk_present_queue_lock(void) { assert(!gfx_locked && !present_locked); present_locked = 1; }
void vk_present_queue_unlock(void) { assert(!gfx_locked && present_locked); present_locked = 0; }
static void plat_rmutex_lock(int *m) { assert(m == &g_pl && !*m); *m = 1; }
static void plat_rmutex_unlock(int *m) { assert(m == &g_pl && *m); *m = 0; }
static int plat_rmutex_trylock(int *m) {
    if (refuse_trylock) return 0;
    plat_rmutex_lock(m);
    return 1;
}
static int32_t plat_xchg32(volatile int32_t *p, int32_t n) { int32_t old = *p; *p = n; return old; }
static int32_t plat_cas32(volatile int32_t *p, int32_t n, int32_t expect) {
    int32_t old = *p;
    if (old == expect) *p = n;
    return old;
}
static int32_t plat_inc32(volatile int32_t *p) { return ++*p; }
void gfx_window_start(void) { assert(g_started); }
int wsys_minimized(void) { return minimized; }
void wsys_client_size(int *w, int *h) { *w = (int)resize_width; *h = (int)resize_height; }
void wsys_resize(int w, int h) { resize_width = (unsigned)w; resize_height = (unsigned)h; }
static VkPresentModeKHR pick_present_mode(VkPhysicalDevice p) { assert(p == test_ctx.phys); return VK_PRESENT_MODE_FIFO_KHR; }
static int present_split(void) { return test_ctx.present_queue != test_ctx.gfx_queue; }
static int present_slot_ready(unsigned slot) { (void)slot; abort(); }
static int present_slot_image(unsigned slot) { (void)slot; abort(); }
static int ng_ready(void) { return 0; }
static struct { int fresh; uint64_t n; VkSemaphore copied, rendered; } ng;
static void ng_wait_signaled(uint64_t n) { (void)n; abort(); }
static void ng_hand(uint32_t count, int set, uint64_t n) {
    (void)count; (void)set; (void)n; abort();
}
static void ng_drain(void) { assert(g_pl && !gfx_locked && !present_locked); mark(DRAIN); }
static void teardown_dependency(void) { assert(retired && g_pl); releases++; }
static void ng_release(void) { teardown_dependency(); }
static void menu_vk_release(void) { teardown_dependency(); }
void vk_fsr_release(void) { teardown_dependency(); }
void vk_color_release(void) { teardown_dependency(); }
void vk_hdr_release(void) { teardown_dependency(); }
void vk_contact_release(void) { teardown_dependency(); }
static void free_thumbs(void) { teardown_dependency(); }
static void save_capture(const char *filename) { (void)filename; abort(); }
void vmaDestroyImage(VmaAllocator a, VkImage image, VmaAllocation memory) {
    (void)a; (void)image; (void)memory; abort();
}
void vmaDestroyBuffer(VmaAllocator a, VkBuffer buffer, VmaAllocation memory) {
    (void)a; (void)buffer; (void)memory; abort();
}
VkResult vmaInvalidateAllocation(VmaAllocator a, VmaAllocation m, VkDeviceSize offset, VkDeviceSize size) {
    assert(g_pl && graphics_submitted && a == test_ctx.vma && m == g_cap_alloc && !offset && size == VK_WHOLE_SIZE);
    mark(CAPTURE);
    return VK_SUCCESS;
}
int vk_hdr_wanted(void) { return 0; }
int vk_hdr_surface_format(const VkSurfaceFormatKHR *f, uint32_t n, VkSurfaceFormatKHR *out) {
    (void)f; (void)n; (void)out; abort();
}
void vk_hdr_set_active(int on) { assert(!on); }
void vk_hdr_metadata(VkSwapchainKHR sc, int init) { (void)sc; (void)init; abort(); }
int vk_ngxfg_wanted(void) { return 0; }
int vk_fg_wanted(void) { return 0; }
int vk_fg_active(void) { return 0; }
int vk_dlssg_active(void) { return 0; }
VkResult vk_fg_acquire(VkSwapchainKHR sc, uint64_t ns, VkSemaphore s, uint32_t *i) {
    (void)sc; (void)ns; (void)s; (void)i; abort();
}
VkResult vk_dlssg_acquire(VkDevice d, VkSwapchainKHR sc, uint64_t ns, VkSemaphore s, uint32_t *i) {
    (void)d; (void)sc; (void)ns; (void)s; (void)i; abort();
}
VkResult vk_fg_present(const VkPresentInfoKHR *pi) { (void)pi; abort(); }
VkResult vk_dlssg_present(VkQueue q, const VkPresentInfoKHR *pi) { (void)q; (void)pi; abort(); }
int vk_dlssg_input_retirement(VkSemaphore *s, uint64_t *v) { (void)s; (void)v; abort(); }
VkResult vk_fg_create_swapchain(const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc) { (void)ci; (void)sc; abort(); }
VkResult vk_dlssg_create_swapchain(VkDevice d, const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc) {
    (void)d; (void)ci; (void)sc; abort();
}
VkResult vk_fg_get_images(VkSwapchainKHR sc, uint32_t *n, VkImage *i) { (void)sc; (void)n; (void)i; abort(); }
VkResult vk_dlssg_get_images(VkDevice d, VkSwapchainKHR sc, uint32_t *n, VkImage *i) {
    (void)d; (void)sc; (void)n; (void)i; abort();
}
void vk_fg_destroy_swapchain(VkSwapchainKHR sc) { (void)sc; abort(); }
void vk_dlssg_destroy_swapchain(VkDevice d, VkSwapchainKHR sc) { (void)d; (void)sc; abort(); }
void vk_fg_release(void) { abort(); }
VKAPI_ATTR VkResult VKAPI_CALL vkAcquireNextImageKHR(VkDevice d, VkSwapchainKHR sc, uint64_t ns,
                                                     VkSemaphore sem, VkFence fence, uint32_t *i) {
    assert(d == test_ctx.device && sc == g_sc && g_pl && !g_sc_blocked && !gfx_locked && !present_locked);
    assert(ns && !fence && sem == g_acquire[g_frame % FRAMES]);
    mark(ACQUIRE);
    acquire_count++;
    if (acquire_result == VK_SUCCESS || acquire_result == VK_SUBOPTIMAL_KHR) {
        acquired_swapchain = sc;
        acquired_semaphore = sem;
        *i = acquired_index;
    }
    return acquire_result;
}
VKAPI_ATTR VkResult VKAPI_CALL vkWaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t ns) {
    assert(g_pl && d == test_ctx.device && n == 1 && all && ns);
    if (graphics_submitted) {
        assert(*f == g_fence[frame_slot] && resets == compose_count);
        return capture_result;
    }
    frame_slot = g_frame % FRAMES;
    assert(*f == g_fence[frame_slot]);
    if (g_slot_source[frame_slot]) g_slot_source[frame_slot]->completed = 1;
    if (motion_fence_owner[frame_slot]) motion_fence_owner[frame_slot]->completed = 1;
    graphics_waited++;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL vkGetFenceStatus(VkDevice d, VkFence fence) {
    assert(g_pl && d == test_ctx.device && !gfx_locked && !present_locked);
    unsigned slot = (unsigned)(uintptr_t)fence - 91;
    assert(slot < FRAMES && fence == g_fence[slot] && motion_fence_owner[slot]);
    motion_polls++;
    VkResult r = motion_fence_status[slot];
    if (r == VK_SUCCESS) motion_fence_owner[slot]->completed = 1;
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL vkResetFences(VkDevice d, uint32_t n, const VkFence *f) {
    assert(g_pl && d == test_ctx.device && n == 1 && *f == g_fence[frame_slot] && graphics_waited > resets);
    resets++;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f) {
    assert(g_pl && gfx_locked && q == test_ctx.gfx_queue && n == 1 && f == g_fence[frame_slot]);
    assert(si->waitSemaphoreInfoCount == 1 && si->pWaitSemaphoreInfos[0].semaphore == acquired_semaphore);
    if (!si->commandBufferInfoCount) {
        assert(g_sc_blocked && submit_result == VK_ERROR_OUT_OF_DEVICE_MEMORY && !si->signalSemaphoreInfoCount);
        mark(SETTLE);
        settled++;
        return VK_SUCCESS;
    }
    assert(si->pCommandBufferInfos[0].commandBuffer == HANDLE(VkCommandBuffer, 1201));
    assert(si->signalSemaphoreInfoCount == 1 && !si->pSignalSemaphoreInfos[0].value);
    assert(si->pSignalSemaphoreInfos[0].semaphore == g_render_done[acquired_index]);
    mark(COMPOSE);
    compose_count++;
    graphics_signal = si->pSignalSemaphoreInfos[0].semaphore;
    graphics_submitted = submit_result == VK_SUCCESS;
    if (recorded_motion && submit_result != VK_ERROR_OUT_OF_DEVICE_MEMORY)
        motion_fence_owner[frame_slot] = recorded_motion;
    retired = 0;
    return submit_result;
}
VKAPI_ATTR VkResult VKAPI_CALL vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR *pi) {
    assert(g_pl && !gfx_locked && present_locked && q == test_ctx.present_queue);
    assert(pi->waitSemaphoreCount == 1 && *pi->pWaitSemaphores == graphics_signal);
    assert(pi->swapchainCount == 1 && *pi->pSwapchains == acquired_swapchain && *pi->pImageIndices == acquired_index);
    mark(FLIP);
    flip_count++;
    return display_result;
}
VKAPI_ATTR VkResult VKAPI_CALL vkQueueWaitIdle(VkQueue q) { (void)q; abort(); }
VkResult vk_device_wait_idle(void) {
    assert(g_pl && !gfx_locked && !present_locked);
    mark(IDLE);
    retired = idle_result == VK_SUCCESS;
    if (retired) {
        for (unsigned i = 0; i < FRAMES; ++i) {
            if (g_slot_source[i]) g_slot_source[i]->completed = 1;
            if (motion_fence_owner[i]) motion_fence_owner[i]->completed = 1;
        }
    }
    return idle_result;
}
VKAPI_ATTR VkResult VKAPI_CALL vkWaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo *wi, uint64_t ns) {
    assert(g_pl && retired && d == test_ctx.device && wi->semaphoreCount == 1 && ns);
    assert(*wi->pSemaphores == HANDLE(VkSemaphore, 117) && *wi->pValues == 53);
    mark(SDK);
    sdk_waits++;
    return sdk_result;
}
VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice p, VkSurfaceKHR s,
                                                                        VkSurfaceCapabilitiesKHR *caps) {
    assert(p == test_ctx.phys && s == g_surface);
    *caps = (VkSurfaceCapabilitiesKHR){.currentExtent = {UINT32_MAX, UINT32_MAX}, .minImageCount = 2};
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice p, VkSurfaceKHR s,
                                                                   uint32_t *n, VkSurfaceFormatKHR *fo) {
    assert(p == test_ctx.phys && s == g_surface && n);
    *n = 1;
    if (fo) *fo = (VkSurfaceFormatKHR){VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateSwapchainKHR(VkDevice d, const VkSwapchainCreateInfoKHR *ci,
                                                   const VkAllocationCallbacks *a, VkSwapchainKHR *out) {
    assert(g_pl && gfx_locked && retired && d == test_ctx.device && !a);
    assert(ci->oldSwapchain == g_sc && ci->surface == g_surface && ci->minImageCount == 3);
    assert(ci->imageExtent.width == resize_width && ci->imageExtent.height == resize_height);
    assert(g_present_slots[0].retire_value == 0);
    mark(CREATE);
    *out = HANDLE(VkSwapchainKHR, 400 + ++created);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL vkGetSwapchainImagesKHR(VkDevice d, VkSwapchainKHR sc, uint32_t *n, VkImage *out) {
    assert(g_pl && gfx_locked && d == test_ctx.device && sc == g_sc);
    assert(!out || *n == 3);
    *n = 3;
    if (out)
        for (unsigned i = 0; i < *n; ++i) out[i] = HANDLE(VkImage, (uintptr_t)sc * 10 + i);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateSemaphore(VkDevice d, const VkSemaphoreCreateInfo *ci,
                                                 const VkAllocationCallbacks *a, VkSemaphore *out) {
    static uintptr_t ordinal = 500;
    assert(g_pl && gfx_locked && d == test_ctx.device && ci && !a);
    *out = HANDLE(VkSemaphore, ++ordinal);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateImageView(VkDevice d, const VkImageViewCreateInfo *ci,
                                                 const VkAllocationCallbacks *a, VkImageView *out) {
    assert(g_pl && gfx_locked && d == test_ctx.device && !a && ci->image);
    *out = HANDLE(VkImageView, (uintptr_t)ci->image + 4000);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL vkDestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) {
    assert(g_pl && retired && d == test_ctx.device && v && !a);
}
VKAPI_ATTR void VKAPI_CALL vkDestroySemaphore(VkDevice d, VkSemaphore s, const VkAllocationCallbacks *a) {
    assert(g_pl && retired && d == test_ctx.device && !a);
    if ((uintptr_t)s > 500) {
        assert(destroyed > render_done_drops / 3);
        render_done_drops++;
        mark(DROP_RENDER_DONE);
    }
}
VKAPI_ATTR void VKAPI_CALL vkDestroyFence(VkDevice d, VkFence f, const VkAllocationCallbacks *a) {
    (void)f;
    assert(g_pl && retired && d == test_ctx.device && !a);
}
VKAPI_ATTR void VKAPI_CALL vkDestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) {
    assert(g_pl && retired && d == test_ctx.device && p == g_pool && !a);
}
VKAPI_ATTR void VKAPI_CALL vkDestroySwapchainKHR(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks *a) {
    assert(g_pl && retired && d == test_ctx.device && sc == g_sc && !a);
    mark(DROP);
    destroyed++;
}
VKAPI_ATTR void VKAPI_CALL vkDestroySurfaceKHR(VkInstance i, VkSurfaceKHR s, const VkAllocationCallbacks *a) {
    assert(g_pl && retired && i == test_ctx.instance && s == g_surface && !a);
}
''' + helpers + r'''
static int present_snapshot_copy(PendingFlip *p) { (void)p; abort(); }
static void present_slot_drop(struct PresentSlot *p) { (void)p; teardown_dependency(); }
''' + selected + compose + function(source, 'vk_present_blit') + r'''
static void setup(void) {
    test_ctx.device = HANDLE(VkDevice, 21);
    test_ctx.gfx_queue = HANDLE(VkQueue, 22);
    test_ctx.present_queue = HANDLE(VkQueue, 23);
    test_ctx.phys = HANDLE(VkPhysicalDevice, 24);
    test_ctx.instance = HANDLE(VkInstance, 25);
    g_surface = HANDLE(VkSurfaceKHR, 71);
    g_pool = HANDLE(VkCommandPool, 75);
    for (unsigned i = 0; i < FRAMES; ++i) {
        g_acquire[i] = HANDLE(VkSemaphore, 101 + i);
        g_fence[i] = HANDLE(VkFence, 91 + i);
    }
    (void)g_scaler;
    g_started = 1;
    gfx_window_resize(800, 500);
    assert(g_sc_generation == 1 && !g_sc_blocked && created == 1 && !destroyed);
    assert(!g_sc_hdr && g_sc_fmt == VK_FORMAT_R8G8B8A8_UNORM && !g_cap_ptr && !g_cap_size);
    acquired_index = 2;
    ntrace = 0;
}

static VkPresentSourceHandoff compose_with_motion(unsigned source_index, VkDlaaFgSizeUse **temporal) {
    graphics_submitted = 0;
    g_cap_valid = 0;
    recorded_motion = NULL;
    frontend_source = &sources[source_index];
    VkPresentSourceHandoff result = vk_present_blit(HANDLE(VkImage, 71), VK_IMAGE_LAYOUT_GENERAL,
                                                   VK_FORMAT_R8G8B8A8_UNORM, 320, 180, NULL,
                                                   &frontend_source, temporal);
    assert(!selected_motion);
    return result;
}

static VkPresentSourceHandoff compose_frame(unsigned source_index) { return compose_with_motion(source_index, NULL); }

static void resize_and_release(void) {
    assert(compose_frame(0) == VK_PRESENT_SOURCE_GFX_SUBMITTED);
    VkSwapchainKHR first_swapchain = g_sc;
    VkSemaphore first_done = g_flip.render_done;
    assert(g_flip.phase == FLIP_READY && g_flip.generation == 1 && g_flip.swapchain == first_swapchain);
    assert(g_flip.queue == test_ctx.present_queue && g_flip.slot == 0 && g_flip.index == 2);
    assert(first_done == g_render_done[2] && g_cap_valid && g_cap_w == 800 && g_cap_h == 500);
    assert(!frontend_source && g_slot_source[0] == &sources[0] && !source_releases);
    unsigned at = 0;
    expect(&at, ACQUIRE);
    expect(&at, COMPOSE);
    expect(&at, CAPTURE);
    check_no_driver_progress(at);
    gfx_window_resize(960, 540);
    expect(&at, FLIP);
    expect(&at, DRAIN);
    expect(&at, IDLE);
    expect(&at, CREATE);
    expect(&at, DROP);
    for (unsigned i = 0; i < 3; ++i) expect(&at, DROP_RENDER_DONE);
    check_no_driver_progress(at);
    assert(g_sc != first_swapchain && g_sc_generation == 2 && g_flip.phase == FLIP_NONE);
    assert(g_sc_ext.width == 960 && g_sc_ext.height == 540 && !g_cap_valid);
    assert(created == 2 && destroyed == 1 && flip_count == 1);
    acquired_index = 0;
    assert(compose_frame(1) == VK_PRESENT_SOURCE_GFX_SUBMITTED);
    assert(g_flip.slot == 1 && g_flip.index == 0 && g_flip.render_done != first_done);
    assert(g_flip.swapchain == g_sc && g_flip.generation == 2 && g_cap_w == 960 && g_cap_h == 540);
    assert(g_slot_source[1] == &sources[1] && !source_releases);
    plat_rmutex_lock(&g_pl);
    assert(flip_locked() && !flip_locked());
    plat_rmutex_unlock(&g_pl);
    assert(flip_count == 2);
    acquired_index = 1;
    assert(compose_frame(2) == VK_PRESENT_SOURCE_GFX_SUBMITTED);
    assert(source_releases == 1 && sources[0].released && !sources[1].released && !sources[2].released);
    assert(g_slot_source[0] == &sources[2] && g_slot_source[1] == &sources[1]);
    gfx_window_release_vk();
    assert(!g_started && !g_sc && !g_pl && destroyed == 2 && render_done_drops == 6);
    assert(source_releases == 3 && !g_slot_source[0] && !g_slot_source[1]);
    at = ntrace;
    unsigned dependencies = releases;
    gfx_window_release_vk();
    assert(releases == dependencies);
    check_no_driver_progress(at);
}

static void no_handoff(void) {
    use_motion = 1;
    frontend_motion = &motion[0];
    acquire_result = VK_TIMEOUT;
    assert(compose_with_motion(0, &frontend_motion) == VK_PRESENT_SOURCE_UNSENT);
    assert(acquire_count == 1 && !g_cap_valid && !compose_count && !resets && !g_flip.phase);
    assert(frontend_source == &sources[0] && !g_slot_source[0] && !source_releases);
    assert(frontend_motion == &motion[0] && !motion[0].consumed && !motion_releases);
    acquire_result = VK_SUCCESS;
    submit_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(compose_with_motion(0, &frontend_motion) == VK_PRESENT_SOURCE_UNSENT);
    assert(g_sc_blocked && g_dirty && settled == 1 && !flip_count && !g_cap_valid && !g_flip.phase);
    assert(frontend_source == &sources[0] && !g_slot_source[0] && !source_releases);
    assert(frontend_motion == &motion[0] && motion[0].consumed && !motion_releases);
    vk_present_retire_temporal_inputs();
    assert(!motion_polls && !motion_releases);
    unsigned at = 0;
    expect(&at, ACQUIRE);
    expect(&at, ACQUIRE);
    expect(&at, COMPOSE);
    expect(&at, SETTLE);
    check_no_driver_progress(at);
}

static void uncertain_submit(VkResult result) {
    use_motion = 1;
    frontend_motion = &motion[0];
    motion_fence_status[0] = VK_SUCCESS; // Polling is forbidden without a known submission.
    submit_result = result;
    assert(compose_with_motion(0, &frontend_motion) == VK_PRESENT_SOURCE_UNCERTAIN);
    assert(g_sc_blocked && g_dirty && vk_lost == (result == VK_ERROR_DEVICE_LOST));
    assert(!settled && !g_cap_valid && !g_flip.phase);
    assert(!frontend_source && g_slot_source[0] == &sources[0] && !source_releases);
    assert(!frontend_motion && motion[0].consumed && !motion_releases);
    vk_present_retire_temporal_inputs();
    assert(!motion[0].released && !motion_releases && !motion_polls);
    unsigned at = 0;
    expect(&at, ACQUIRE);
    expect(&at, COMPOSE);
    check_no_driver_progress(at);
    assert(compose_frame(1) == VK_PRESENT_SOURCE_UNSENT);
    assert(frontend_source == &sources[1] && g_slot_source[0] == &sources[0] && !source_releases);
    check_no_driver_progress(at);
}

static void failed_present_and_retirement(void) {
    assert(compose_frame(0) == VK_PRESENT_SOURCE_GFX_SUBMITTED);
    VkSwapchainKHR previous = g_sc;
    display_result = VK_ERROR_OUT_OF_DATE_KHR;
    idle_result = VK_TIMEOUT;
    g_present_slots[0].retired = HANDLE(VkSemaphore, 117);
    g_present_slots[0].retire_value = 53;
    gfx_window_resize(960, 540);
    assert(g_sc_blocked && g_dirty && g_sc == previous && g_sc_generation == 1);
    assert(!destroyed && created == 1 && !sdk_waits && g_present_slots[0].retire_value == 53);
    assert(!g_flip.phase && flip_count == 1);
    idle_result = VK_SUCCESS;
    sdk_result = VK_TIMEOUT;
    assert(compose_frame(1) == VK_PRESENT_SOURCE_UNSENT);
    assert(acquire_count == 1 && sdk_waits == 1 && !destroyed && g_sc == previous);
    assert(g_present_slots[0].retire_value == 53);
    sdk_result = VK_SUCCESS;
    gfx_window_resize(960, 540);
    assert(!g_sc_blocked && g_sc != previous && g_sc_generation == 2 && destroyed == 1);
    assert(flip_count == 1 && sdk_waits == 2 && !g_present_slots[0].retire_value);
}

static void failed_shutdown(void) {
    use_motion = 1;
    frontend_motion = &motion[0];
    assert(compose_with_motion(0, &frontend_motion) == VK_PRESENT_SOURCE_GFX_SUBMITTED && !frontend_motion);
    VkSwapchainKHR previous = g_sc;
    idle_result = VK_ERROR_DEVICE_LOST;
    fatal_expected = 1;
    if (setjmp(fatal_return) == 0) {
        gfx_window_release_vk();
        abort();
    }
    assert(vk_lost && g_started && g_sc == previous && !destroyed && !releases && g_flip.phase == FLIP_READY);
    assert(g_slot_source[0] == &sources[0] && !source_releases);
    assert(!motion_releases);
}

static void motion_receipts(void) {
    capture_result = VK_TIMEOUT;
    motion_fence_status[0] = motion_fence_status[1] = VK_NOT_READY;
    use_motion = 1;
    frontend_motion = &motion[0];
    assert(compose_with_motion(0, &frontend_motion) == VK_PRESENT_SOURCE_GFX_SUBMITTED && !frontend_motion);
    refuse_trylock = 1;
    vk_present_retire_temporal_inputs();
    assert(!motion_polls && !motion_releases);
    refuse_trylock = 0;
    vk_present_retire_temporal_inputs();
    assert(motion_polls == 1 && !motion_releases);
    frontend_motion = &motion[1];
    assert(compose_with_motion(1, &frontend_motion) == VK_PRESENT_SOURCE_GFX_SUBMITTED && !frontend_motion);
    assert(!motion_releases); // The previous slot's display flip and the new handoff do not prove GPU completion.
    motion_fence_status[0] = VK_ERROR_UNKNOWN;
    motion_fence_status[1] = VK_SUCCESS;
    vk_present_retire_temporal_inputs();
    assert(motion_polls == 3 && motion_releases == 1 && motion[1].released && !motion[0].released);
    motion_fence_status[0] = VK_SUCCESS;
    vk_present_retire_temporal_inputs();
    vk_present_retire_temporal_inputs();
    assert(motion_polls == 4 && motion_releases == 2 && motion[0].released);
    use_motion = 0;
    frontend_motion = &motion[2];
    assert(compose_with_motion(2, &frontend_motion) == VK_PRESENT_SOURCE_GFX_SUBMITTED);
    assert(frontend_motion == &motion[2] && !motion[2].consumed);
    vk_present_retire_temporal_inputs();
    gfx_window_release_vk();
    assert(motion_polls == 4 && motion_releases == 2 && !motion[2].released);
}

static void motion_reuse_and_shutdown(void) {
    use_motion = 1;
    frontend_motion = &motion[0];
    assert(compose_with_motion(0, &frontend_motion) == VK_PRESENT_SOURCE_GFX_SUBMITTED && !frontend_motion);
    frontend_motion = &motion[1];
    assert(compose_with_motion(1, &frontend_motion) == VK_PRESENT_SOURCE_GFX_SUBMITTED && !frontend_motion);
    frontend_motion = &motion[2];
    assert(compose_with_motion(2, &frontend_motion) == VK_PRESENT_SOURCE_GFX_SUBMITTED && !frontend_motion);
    assert(motion_releases == 1 && motion[0].released && !motion[1].released && !motion[2].released);
    gfx_window_release_vk();
    gfx_window_release_vk();
    assert(motion_releases == 3 && motion[1].released && motion[2].released && !motion_polls);
}

static void failed_flip(VkResult result, FlipPhase phase) {
    capture_result = VK_TIMEOUT;
    assert(compose_frame(0) == VK_PRESENT_SOURCE_GFX_SUBMITTED);
    PendingFlip attempted = g_flip;
    assert(!g_cap_valid && attempted.phase == FLIP_READY && !source_releases);
    display_result = result;
    plat_rmutex_lock(&g_pl);
    assert(!flip_locked() && !flip_locked());
    plat_rmutex_unlock(&g_pl);
    assert(flip_count == 1 && g_sc_blocked && g_dirty && g_flip.phase == phase);
    assert(g_flip.generation == attempted.generation && g_flip.swapchain == attempted.swapchain);
    assert(g_flip.index == attempted.index && g_flip.render_done == attempted.render_done && !source_releases);
    idle_result = VK_TIMEOUT;
    gfx_window_resize(960, 540);
    assert(g_flip.phase == phase && g_sc == attempted.swapchain && g_sc_generation == attempted.generation);
    assert(flip_count == 1 && !destroyed && created == 1 && !source_releases);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    setup();
    if (!strcmp(argv[1], "resize")) resize_and_release();
    else if (!strcmp(argv[1], "unsent")) no_handoff();
    else if (!strcmp(argv[1], "uncertain")) uncertain_submit(VK_ERROR_DEVICE_LOST);
    else if (!strcmp(argv[1], "uncertain-without-loss")) uncertain_submit(VK_ERROR_UNKNOWN);
    else if (!strcmp(argv[1], "failed-present")) failed_present_and_retirement();
    else if (!strcmp(argv[1], "failed-shutdown")) failed_shutdown();
    else if (!strcmp(argv[1], "unsent-flip")) failed_flip(VK_ERROR_OUT_OF_DEVICE_MEMORY, FLIP_UNSENT);
    else if (!strcmp(argv[1], "uncertain-flip")) failed_flip(VK_ERROR_UNKNOWN, FLIP_UNCERTAIN);
    else if (!strcmp(argv[1], "motion")) motion_receipts();
    else if (!strcmp(argv[1], "motion-reuse")) motion_reuse_and_shutdown();
    else abort();
    return 0;
}
'''


def main():
    fixture = wsi_fixture((ROOT / 'runtime/gfx_present.c').read_text())
    cc = os.environ.get('CC') or shutil.which('clang')
    if not cc:
        raise SystemExit('Clang is required (set CC)')
    toolchain = Path(shutil.which(cc) or cc).resolve()
    vma = Path(os.environ.get('VMA_INCLUDE', toolchain.parent.parent / 'include' / 'vma'))
    env = dict(os.environ, PATH=str(toolchain.parent) + os.pathsep + os.environ.get('PATH', ''))
    with tempfile.TemporaryDirectory(prefix='present-ownership-') as directory:
        c = Path(directory) / 'check.c'
        exe = Path(directory) / ('check.exe' if os.name == 'nt' else 'check')
        c.write_text(fixture)
        subprocess.run([str(toolchain), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=undefined', '-fsanitize-trap=undefined',
                        '-I' + str(ROOT / 'runtime'), '-I' + str(vma), str(c), '-o', str(exe)],
                       env=env, check=True)
        for case in ('resize', 'unsent', 'uncertain', 'uncertain-without-loss', 'failed-present', 'failed-shutdown',
                     'unsent-flip', 'uncertain-flip', 'motion', 'motion-reuse'):
            subprocess.run([str(exe), case], env=env, check=True)
    print('Present ownership: native handoff, resize, temporal fence retirement and checked teardown passed')


if __name__ == '__main__':
    main()
