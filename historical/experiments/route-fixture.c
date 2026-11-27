#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <assert.h>
typedef int SRWLOCK;
#define SRWLOCK_INIT 0
#define AcquireSRWLockExclusive(p) ((void)(p))
#define ReleaseSRWLockExclusive(p) ((void)(p))
int hos_match_mode;
static FILE *match_trace;
static SRWLOCK match_lock = SRWLOCK_INIT;
static int64_t match_world = -1;
static float match_pos[3], match_yaw, match_pitch;
static int match_pos_ready;
static uint64_t match_buttons;
static int32_t match_ly;

void hos_match_position(const float p[3]) {
    AcquireSRWLockExclusive(&match_lock);
    memcpy(match_pos, p, sizeof match_pos);
    if (isfinite(p[0]) && isfinite(p[2]) && fabsf(p[0]) + fabsf(p[2]) >= 1.0f) match_pos_ready = 1;
    ReleaseSRWLockExclusive(&match_lock);
}
void hos_match_camera(float yaw, float pitch) {
    AcquireSRWLockExclusive(&match_lock);
    match_yaw = yaw;
    match_pitch = pitch;
    ReleaseSRWLockExclusive(&match_lock);
}
int hos_match_input(uint64_t *buttons, int32_t stick[4]) {
    AcquireSRWLockExclusive(&match_lock);
    const int64_t w = match_world;
    if (w >= 0) {
        const int moving = w >= 5000000 && w < (hos_match_mode == 1 ? 20000000 : 70000000);
        match_buttons = hos_match_mode == 1 && w >= 1000000 && w < 1150000 ? 256 :
                        hos_match_mode == 2 && moving ? 1 : 0;
        match_ly = moving ? 32767 : 0;
        *buttons = match_buttons;
        memset(stick, 0, 4 * sizeof *stick);
        stick[1] = match_ly;
    }
    ReleaseSRWLockExclusive(&match_lock);
    return w >= 0;
}
void hos_match_present(int64_t frame, int64_t now, uint32_t seconds_bits) {
    static int64_t prev, flushed;
    float step;
    memcpy(&step, &seconds_bits, sizeof step);
    AcquireSRWLockExclusive(&match_lock);
    if (match_world < 0) {
        if (match_pos_ready && step > 0) match_world = 0;
    } else if (step > 0) match_world += (int64_t)(step * 1e6 + 0.5);
    const int64_t w = match_world;
    float x = match_pos[0], y = match_pos[1], z = match_pos[2], yaw = match_yaw, pitch = match_pitch;
    uint64_t buttons = match_buttons;
    int32_t ly = match_ly;
    ReleaseSRWLockExclusive(&match_lock);
    if (match_trace) {
        fprintf(match_trace,"%lld,%lld,%lld,%lld,%.8g,%.8g,%.8g,%.8g,%.8g,%llu,%d\n",
                (long long)frame,(long long)now,(long long)(prev ? now-prev : 0),(long long)w,
                x,y,z,yaw,pitch,(unsigned long long)buttons,(int)ly);
        if (now - flushed >= 250000000) { fflush(match_trace); flushed = now; }
    }
    prev = now;
}
int main(void) {
    float p[3]={10,2,-18}, step=.001f;
    uint32_t bits;
    memcpy(&bits,&step,4);
    for(int scene=1;scene<=2;scene++) {
        hos_match_mode=scene; match_world=-1; match_pos_ready=0;
        uint64_t buttons=123; int32_t sticks[4]={0};
        assert(!hos_match_input(&buttons,sticks) && buttons==123);
        hos_match_position(p);
        hos_match_present(1,1000,bits);
        assert(match_world==0);
        for(int ms=0;ms<=71000;ms++) {
            assert(match_world==ms*1000LL);
            assert(hos_match_input(&buttons,sticks));
            int forward=ms>=5000 && ms<(scene==1?20000:70000);
            assert(sticks[1]==forward*32767);
            assert(buttons==(scene==1 && ms>=1000 && ms<1150?256:scene==2 && forward?1:0));
            hos_match_present(ms+2,(ms+2)*1000000LL,bits);
        }
    }
    puts("Both routes passed every millisecond of controller and world-clock checks.");
}