// Exercise overlapping game and presentation work without initializing a GPU.
#include "../runtime/vk_dlssg.c"
#include <assert.h>

static int tokens[3];
static unsigned requests, begins, ends, tags;
static void *expected_present;

static void *request_token(uint32_t frame, int begin, int sleep) {
    ++requests;
    assert(begin && frame == requests);
    return frame <= 3 ? &tokens[frame - 1] : NULL;
}

static void submit_marker(void *token, int end) {
    if (end) {
        assert(token == expected_present);
        ++ends;
    } else {
        assert(begins < 3 && token == &tokens[begins]);
        ++begins;
    }
}

static int tag_frame(void *token, VkCommandBuffer cb, const Nx2SlImage *depth, const Nx2SlImage *motion,
                     const Nx2SlImage *hudless, const Nx2SlImage *ui, const Nx2SlCamera *camera,
                     uint32_t width, uint32_t height, int multiplier) {
    assert(token == expected_present);
    ++tags;
    return 0;
}

static void present(void *token, unsigned index) {
    const int rect[4] = {0, 0, 1280, 720};
    expected_present = &tokens[index];
    vk_dlssg_present_frame(token);
    vk_dlssg_frame(VK_NULL_HANDLE, (VkExtent2D){1280, 720}, rect, 0, NULL, NULL);
    vk_dlssg_submitted();
}

int main(void) {
    S.active = 1;
    S.token = request_token;
    S.submit = submit_marker;
    S.frame = tag_frame;
    vk_dlssg_frame_start();
    vk_dlssg_frame_start();
    vk_dlssg_submit_start();
    vk_dlssg_submit_start();
    void *first = vk_dlssg_game_present();
    vk_dlssg_frame_start();
    void *second = vk_dlssg_game_present();
    present(first, 0);
    void *third = vk_dlssg_game_present();
    present(second, 1);
    present(third, 2);
    assert(requests == 3 && begins == 3 && ends == 3 && tags == 3);
    void *failed = vk_dlssg_game_present();
    assert(!failed && requests == 4 && begins == 3);
    S.active = 0;
    void *inactive = vk_dlssg_game_present();
    assert(!inactive && requests == 4);
    puts("DLSS-G frame-token checks passed");
}

// The scheduler test supplies the order in which each thread enters these calls.
void plat_mutex_lock(PlatMutex *mutex) {}
void plat_mutex_unlock(PlatMutex *mutex) {}
uint64_t kern_now_ns(void) { return 1000; }
const char *cfg_get(const char *name) { return "1"; }
const char *cfg_value(const char *name) { return ""; }
void rt_log(const char *format, ...) {}
int menu_is_open(void) { return 0; }
void gfx_window_mark_dirty(void) {}
int vk_dlaa_wanted(void) { return 1; }
int vk_dlaa_hudless_wanted;
int vk_dlaa_fg_inputs(VkFfxImage *depth, VkFfxImage *motion, float *x, float *y, int *reset) { return 0; }
int vk_dlaa_fg_views(VkImageView *depth, VkImageView *motion, VkImageUsageFlags usage[2]) { return 0; }
int vk_dlaa_fg_camera(VkDlaaCamera *camera) { return 0; }
