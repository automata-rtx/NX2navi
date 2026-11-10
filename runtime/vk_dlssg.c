// DLSS Frame Generation (NX2NAVI_FRAMEGEN = dlss; applies after a restart) through nx2navi_dlssg.dll
// (runtime/dlssg/nx2_sl.cpp), which drives NVIDIA Streamline. Like AMD's frame generation (vk_fg.cpp) it needs DLSS or
// FSR 3.1 upscaling on, whose depth, motion vectors and camera it hands over, and an RTX 40 or 50 GPU.
//
// The DLL and Streamline (sl.interposer.dll and its plugins, nvngx_dlssg.dll) sit next to the game. The instance and
// device are created through Streamline's proxies (vk_device.c), so it can add the extensions, features and queues
// DLSS-G needs; the present path calls Streamline's swapchain functions (gfx_present.c), and every present records the
// frame's constants and tags first (vk_dlssg_frame). Generation pauses while the menu is open.
//
// The live multiplier counts the rendered frame and the generated frames. The display cap uses the
// active multiplier reported by the bridge, including while interpolation is paused.

// DLSS-G needs Reflex, whose low-latency mode paces the game (NX2NAVI_REFLEX, default 1; 0 off, 2 on with boost): the
// game's frame sleeps in Reflex where it starts (its acquire of a window image), and each frame carries the latency
// markers from that start to the host present, all with the frame's number, the count of the game's presents up to it.
// The mode is the swapchain's, so it is set again after each one (vk_dlssg_create_swapchain).
#ifdef _WIN32
#include <windows.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "platform/platform.h"
#include "vk.h"
#include "vk_dlaa.h"
#include "vk_dlssg.h"
#include "dlssg/nx2_sl.h"
#include "ui/menu.h"
#include "gfx_wsys.h"

static struct {
    int wanted, loaded, active;
    int fail;            // DLSSG_NO_FILES or DLSSG_NO_GPU when it was wanted and does not run (vk_dlssg_status)
    int max_multiplier;
    PFN_nx2sl_active_multiplier active_multiplier;
    PFN_nx2sl_token token;
    PFN_nx2sl_suspend suspend;
    PFN_nx2sl_submit submit;
    PFN_nx2sl_init init;
    PFN_nx2sl_instance_proc gipa;
    PFN_nx2sl_device_proc gdpa;
    PFN_nx2sl_available available;
    PFN_nx2sl_frame frame;
    PFN_nx2sl_present_marker marker;
    uint32_t submitting;
    PFN_nx2sl_output_frames shown;
    PFN_nx2sl_reflex_mode reflex;
    uint32_t game;   // the game's presents (vk_dlssg_game_present)
    void *game_token;      // protected by frame_lock until handed to the replay job
    void *present_token;   // owned by the present thread
    uint32_t started;      // the last frame vk_dlssg_frame_start started
    uint64_t hosted_ns;    // kern_now_ns after the last host present
    PFN_nx2sl_shutdown shutdown;
    PFN_vkCreateSwapchainKHR create_sc;
    PFN_vkDestroySwapchainKHR destroy_sc;
    PFN_vkGetSwapchainImagesKHR images;
    PFN_vkAcquireNextImageKHR acquire;
    PFN_vkQueuePresentKHR present;
} S = {.wanted = -1, .fail = DLSSG_NO_FILES};

static void sl_line(const char *line) { rt_log("%s", line); }

static int reflex_mode(void) {
    static int m = -1;
    if (m < 0) {
        const char *s = cfg_get("NX2NAVI_REFLEX");
        m = s && *s ? atoi(s) : 1;
        if (m < 0 || m > 2) m = 1;
    }
    return m;
}

int vk_dlssg_wanted(void) {
    if (S.wanted < 0) {
        S.wanted = !strcmp(cfg_value("NX2NAVI_FRAMEGEN"), "dlss");
        if (S.wanted && !vk_dlaa_wanted()) {
            rt_log("dlssg: frame generation needs DLSS or FSR 3.1 upscaling (any mode): off");
            S.wanted = 0;
        }
    }
    return S.wanted;
}

int vk_dlssg_early(void) {
    if (!vk_dlssg_wanted()) return 0;
    if (S.loaded) return S.loaded > 0;
    S.loaded = -1;
#ifdef _WIN32
    wchar_t dir[MAX_PATH], path[MAX_PATH + 32];
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
    while (n && dir[n - 1] != L'\\') n--;
    dir[n ? n - 1 : 0] = 0;
    swprintf(path, MAX_PATH + 32, L"%ls\\nx2navi_dlssg.dll", dir);
    HMODULE m = LoadLibraryW(path);
    if (!m) {
        rt_log("dlssg: nx2navi_dlssg.dll is not next to the game: DLSS Frame Generation off");
        return 0;
    }
    PFN_nx2sl_version ver = (PFN_nx2sl_version)(void *)GetProcAddress(m, "nx2sl_version");
    S.init = (PFN_nx2sl_init)(void *)GetProcAddress(m, "nx2sl_init");
    S.gipa = (PFN_nx2sl_instance_proc)(void *)GetProcAddress(m, "nx2sl_instance_proc");
    S.gdpa = (PFN_nx2sl_device_proc)(void *)GetProcAddress(m, "nx2sl_device_proc");
    S.available = (PFN_nx2sl_available)(void *)GetProcAddress(m, "nx2sl_available");
    S.frame = (PFN_nx2sl_frame)(void *)GetProcAddress(m, "nx2sl_frame");
    S.marker = (PFN_nx2sl_present_marker)(void *)GetProcAddress(m, "nx2sl_present_marker");
    S.token = (PFN_nx2sl_token)(void *)GetProcAddress(m, "nx2sl_token");
    S.submit = (PFN_nx2sl_submit)(void *)GetProcAddress(m, "nx2sl_submit");
    S.suspend = (PFN_nx2sl_suspend)(void *)GetProcAddress(m, "nx2sl_suspend");
    S.active_multiplier = (PFN_nx2sl_active_multiplier)(void *)GetProcAddress(m, "nx2sl_active_multiplier");
    S.shown = (PFN_nx2sl_output_frames)(void *)GetProcAddress(m, "nx2sl_output_frames");
    S.shutdown = (PFN_nx2sl_shutdown)(void *)GetProcAddress(m, "nx2sl_shutdown");
    S.reflex = (PFN_nx2sl_reflex_mode)(void *)GetProcAddress(m, "nx2sl_reflex_mode");
    if (!ver || ver() != NX2SL_VERSION || !S.init || !S.gipa || !S.gdpa || !S.available || !S.frame || !S.marker ||
        !S.token || !S.submit || !S.suspend || !S.active_multiplier || !S.shown || !S.reflex || !S.shutdown) {
        rt_log("dlssg: nx2navi_dlssg.dll is from another build: DLSS Frame Generation off");
        return 0;
    }
    if (!S.init(dir, sl_line)) return 0;
    S.loaded = 1;
    return 1;
#else
    return 0;
#endif
}

VkResult vk_dlssg_create_instance(const VkInstanceCreateInfo *ci, VkInstance *out) {
    PFN_vkCreateInstance f = S.loaded > 0 ? (PFN_vkCreateInstance)S.gipa()(VK_NULL_HANDLE, "vkCreateInstance") : NULL;
    return f ? f(ci, NULL, out) : vkCreateInstance(ci, NULL, out);
}

// An instance function through the interposer while Streamline is loaded, else NULL (the caller takes the loader's).
// The window surface goes through it: Streamline learns the window a swapchain shows from vkCreateWin32SurfaceKHR, and
// without that its swapchain hook found "no window corresponding to this application" and generated no frames.
PFN_vkVoidFunction vk_dlssg_instance_proc(VkInstance inst, const char *name) {
    return S.loaded > 0 ? S.gipa()(inst, name) : NULL;
}

// The interposer's vkCreateDevice finds the device's instance in a map its own vkEnumeratePhysicalDevices fills; a
// physical device enumerated through the loader alone left it a null instance, so the plugins got an empty instance
// table and sl.common called a null GetPhysicalDeviceMemoryProperties while it set up. Enumerate through it as well.
VkResult vk_dlssg_enumerate(VkInstance inst, uint32_t *n, VkPhysicalDevice *pd) {
    PFN_vkEnumeratePhysicalDevices f =
        S.loaded > 0 ? (PFN_vkEnumeratePhysicalDevices)S.gipa()(inst, "vkEnumeratePhysicalDevices") : NULL;
    return f ? f(inst, n, pd) : vkEnumeratePhysicalDevices(inst, n, pd);
}

VkResult vk_dlssg_create_device(VkInstance inst, VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, VkDevice *out) {
    PFN_vkCreateDevice f = S.loaded > 0 ? (PFN_vkCreateDevice)S.gipa()(inst, "vkCreateDevice") : NULL;
    return f ? f(pd, ci, NULL, out) : vkCreateDevice(pd, ci, NULL, out);
}

void vk_dlssg_device_ready(VkDevice dev) {
    if (S.loaded <= 0) return;
    if (!S.available()) {
        S.fail = DLSSG_NO_GPU;
        return;
    }
    PFN_vkGetDeviceProcAddr g = S.gdpa();
    S.create_sc = (PFN_vkCreateSwapchainKHR)g(dev, "vkCreateSwapchainKHR");
    S.destroy_sc = (PFN_vkDestroySwapchainKHR)g(dev, "vkDestroySwapchainKHR");
    S.images = (PFN_vkGetSwapchainImagesKHR)g(dev, "vkGetSwapchainImagesKHR");
    S.acquire = (PFN_vkAcquireNextImageKHR)g(dev, "vkAcquireNextImageKHR");
    S.present = (PFN_vkQueuePresentKHR)g(dev, "vkQueuePresentKHR");
    S.active = S.create_sc && S.destroy_sc && S.images && S.acquire && S.present;
    rt_log("dlssg: %s", S.active ? "DLSS Frame Generation on the swapchain" : "the swapchain hooks are missing: off");
    if (S.active) vk_dlaa_hudless_wanted = 1;
}

int vk_dlssg_active(void) { return S.active; }

int vk_dlssg_status(void) {
    if (S.active) return DLSSG_RUNS;
    return vk_dlssg_wanted() ? S.fail : DLSSG_NOT_WANTED;
}

int vk_dlssg_multiplier_of(const char *value, int max, const char **why) {
    const char *w = NULL;
    long n = 2;
    if (value && *value) {
        char *end;
        n = strtol(value, &end, 10);
        if (*end == 'x' || *end == 'X') end++;
        if (*end || end == value || n < 2) w = "is outside 2 through 6", n = 2;
        else if (n > NX2SL_MAX_MULTIPLIER) w = "exceeds the supported range", n = NX2SL_MAX_MULTIPLIER;
    }
    if (max >= 2 && n > max) w = "is above what this GPU and driver allow", n = max;
    if (why) *why = w;
    return (int)n;
}

// The limit is unknown until the driver reports it after present.
static int gpu_multiplier_max(int *old_dll) {
    if (old_dll) *old_dll = 0;
    return __atomic_load_n(&S.max_multiplier, __ATOMIC_RELAXED);
}

int vk_dlssg_multiplier_max(int *old_dll) {
    if (old_dll) *old_dll = 0;
    return S.active ? gpu_multiplier_max(old_dll) : 0;
}

int vk_dlssg_multiplier(void) { return S.active ? S.active_multiplier() : 1; }

// The multiplier the setting gives here (present thread), clamped to the GPU's limit; one log line each time the value
// or the limit changes and the value is not taken as it is. Until Streamline reports its limit, one generated frame,
// and no log line about the GPU yet.
static int multiplier_wanted(void) {
    static char last[24];
    static int last_max = -1, m = 2;
    const char *value = cfg_value("NX2NAVI_FRAMEGEN_MULTIPLIER");
    int max = gpu_multiplier_max(NULL);
    if (max == last_max && !strncmp(value, last, sizeof last - 1)) return m;
    snprintf(last, sizeof last, "%s", value);
    last_max = max;
    const char *why;
    int n = vk_dlssg_multiplier_of(value, max, &why);
    if (why) rt_log("dlssg: framegen_multiplier = %s %s (up to %dx here): %dx", value, why, max ? max : NX2SL_MAX_MULTIPLIER, n);
    m = max ? n : 2;
    return m;
}

// vk_device.c: while Streamline is loaded, every device entry point the runtime fetches goes through its interposer, so
// its plugins see the calls they hook (Reflex's frame timing and DLSS-G's presents). NULL keeps the loader's.
PFN_vkGetDeviceProcAddr vk_dlssg_dpa(void) { return S.loaded > 0 && S.gdpa ? S.gdpa() : NULL; }

VkResult vk_dlssg_create_swapchain(VkDevice d, const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc) {
    VkResult r = S.create_sc(d, ci, NULL, sc);
    if (r == VK_SUCCESS) {
        S.reflex(reflex_mode());
        __atomic_store_n(&S.hosted_ns, 0, __ATOMIC_RELAXED);
    }
    return r;
}
void vk_dlssg_destroy_swapchain(VkDevice d, VkSwapchainKHR sc) { S.destroy_sc(d, sc, NULL); }
VkResult vk_dlssg_get_images(VkDevice d, VkSwapchainKHR sc, uint32_t *n, VkImage *img) { return S.images(d, sc, n, img); }
VkResult vk_dlssg_acquire(VkDevice d, VkSwapchainKHR sc, uint64_t t, VkSemaphore sem, uint32_t *idx) {
    return S.acquire(d, sc, t, sem, VK_NULL_HANDLE, idx);
}

VkResult vk_dlssg_present(VkQueue q, const VkPresentInfoKHR *pi) {
    S.marker(0, NULL);
    VkResult r = S.present(q, pi), async = VK_SUCCESS;
    int limit = S.marker(1, &async);
    if (limit) __atomic_store_n(&S.max_multiplier, limit, __ATOMIC_RELAXED);
    if (async == VK_ERROR_DEVICE_LOST || (r == VK_SUCCESS && async != VK_SUCCESS)) r = async;
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)
        __atomic_store_n(&S.hosted_ns, kern_now_ns(), __ATOMIC_RELAXED);
    return r;
}

// Reflex holds the frame's start until the time the driver computes from the measured render and queue times, so the
// game's CPU work ends about when the GPU is free for it; then the frame's first markers. Once a frame: the game may
// acquire again before it presents. No hold while no host present went out for HOLD_IDLE_NS (the window minimized:
// gfx_present.c skips the host presents while the game runs on): the driver then has no present to time the frame by,
// and the sleep would wait out Streamline's half-second timeout each frame.
#define HOLD_IDLE_NS 200000000ull

static PlatMutex frame_lock = PLAT_MUTEX_INIT;

static void start_frame(uint32_t frame, int submit) {
    if (frame != S.started) {
        uint64_t hosted = __atomic_load_n(&S.hosted_ns, __ATOMIC_RELAXED);
        S.game_token = S.token(frame, 1, reflex_mode() && hosted && kern_now_ns() - hosted < HOLD_IDLE_NS);
        if (!S.game_token) return;
        S.started = frame;
    }
    if (submit && frame != S.submitting) {
        S.submit(S.game_token, 0);
        S.submitting = frame;
    }
}

void vk_dlssg_frame_start(void) {
    if (!S.active) return;
    plat_mutex_lock(&frame_lock);
    start_frame(S.game + 1, 0);
    plat_mutex_unlock(&frame_lock);
}

void vk_dlssg_submit_start(void) {
    if (!S.active) return;
    plat_mutex_lock(&frame_lock);
    start_frame(S.game + 1, 1);
    plat_mutex_unlock(&frame_lock);
}

void *vk_dlssg_game_present(void) {
    if (!S.active) return NULL;
    plat_mutex_lock(&frame_lock);
    start_frame(++S.game, 1);
    void *token = S.game_token;
    plat_mutex_unlock(&frame_lock);
    return token;
}

void vk_dlssg_submitted(void) {
    if (S.active) S.submit(S.present_token, 1);
}

void vk_dlssg_suspend(int suspend) { if (S.active) S.suspend(suspend); }

void vk_dlssg_present_frame(void *token) { S.present_token = token; }

uint64_t vk_dlssg_shown(void) { return S.active ? S.shown() : 0; }

void vk_dlssg_frame(VkCommandBuffer cb, VkExtent2D ext, const int to[4], int scene, const Nx2SlImage *hudless, const Nx2SlImage *ui) {
    if (!S.active) return;
    VkFfxImage d = {0}, m = {0};
    VkImageView dv = VK_NULL_HANDLE, mvv = VK_NULL_HANDLE;
    VkImageUsageFlags usage[2] = {0};
    VkDlaaCamera c;
    float jx = 0, jy = 0;
    int reset = 0;
    int inputs = vk_dlaa_fg_inputs(&d, &m, &jx, &jy, &reset);
    int views = inputs && vk_dlaa_fg_views(&dv, &mvv, usage);
    int camera = vk_dlaa_fg_camera(&c);
    int have = scene && views && camera && d.width && d.height && d.width == m.width && d.height == m.height &&
               to[0] >= 0 && to[1] >= 0 && to[2] > 0 && to[3] > 0 &&
               (uint64_t)to[0] + to[2] <= ext.width && (uint64_t)to[1] + to[3] <= ext.height;
    int menu = menu_is_open();
    int on = have && !menu;
    static unsigned frames;
    if (frames++ % 300 == 0)
        rt_log("dlssg: inputs scene=%d depth/motion=%d views=%d camera=%d hudless=%d ui-alpha=%d menu=%d",
               scene, inputs, views, camera, hudless != NULL, ui != NULL, menu);
    Nx2SlImage zd = {d.image, dv, d.format, d.width, d.height, VK_IMAGE_LAYOUT_GENERAL, usage[0]};
    Nx2SlImage zm = {m.image, mvv, m.format, m.width, m.height, VK_IMAGE_LAYOUT_GENERAL, usage[1]};
    Nx2SlCamera k;
    memset(&k, 0, sizeof k);
    if (have) {
        memcpy(k.view_to_clip, c.view_to_clip, 64), memcpy(k.clip_to_view, c.clip_to_view, 64);
        memcpy(k.clip_to_prev_clip, c.clip_to_prev_clip, 64), memcpy(k.prev_clip_to_clip, c.prev_clip_to_clip, 64);
        memcpy(k.pos, c.pos, 12), memcpy(k.up, c.up, 12), memcpy(k.right, c.right, 12), memcpy(k.fwd, c.fwd, 12);
        k.znear = c.znear, k.zfar = c.zfar, k.fov_y = c.fov_y, k.aspect = c.aspect;
        k.jitter[0] = jx, k.jitter[1] = jy;
        k.mv_scale[0] = 1.0f / (float)d.width, k.mv_scale[1] = 1.0f / (float)d.height;   // render pixels
        k.output_rect = (VkRect2D){{to[0], to[1]}, {(uint32_t)to[2], (uint32_t)to[3]}};
        k.reset = reset;
    }
    int result = S.frame(S.present_token, cb, have ? &zd : NULL, have ? &zm : NULL, hudless, ui, have ? &k : NULL, ext.width, ext.height,
            on ? multiplier_wanted() : 0);
    if (result == NX2SL_REBUILD_SWAPCHAIN) gfx_window_mark_dirty();
}

void vk_dlssg_release(void) {
    if (S.loaded > 0 && S.shutdown) S.shutdown();
    S.active = 0;
}
