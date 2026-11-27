// Included after debug_tools.c's private helpers. This translation unit exists only in
// the local diagnostic executable. Commands are published by atomic file replacement;
// only the game thread changes game state. No process-memory or desktop automation.
#include "vk.h"
#include "nvn_api.h"

enum { AD_IDLE, AD_PAD, AD_WARP, AD_DAY, AD_MEASURE, AD_ALIGN, AD_CLOCK };
static struct {
    int init, mode, enabled, phase, failed, measure_day;
    uint64_t id, poll_at, deadline, begin_ns, start_frame, last_frame;
    int64_t start_us, duration_us;
    int32_t axes[4];
    uint64_t buttons;
    char dir[1024], command[1200], response[1200], tag[64], requested_area[64], requested_pos[64];
    float target[3], target_camera[3], target_forward[3];
    double turn, heading;
    uint64_t stable_at;
} ad;
static PlatMutex ad_camera_lock = PLAT_MUTEX_INIT;
static struct { float pos[3], forward[3]; uint64_t ns; } ad_camera;
static volatile int ad_day = -1, ad_day_request = -1, ad_day_result;
static volatile uint32_t ad_day_flags;
static volatile uint64_t ad_day_ns;
typedef struct {
    uint64_t frame, ns;
    int64_t world_us;
    int day, phase;
    float player[3], camera[3], forward[3];
} AdSample;
enum { AD_SAMPLES = 16000 }; // Over a minute at 240 rendered frames/s; bounded, never reallocates in a measurement.
static AdSample *ad_samples;
static unsigned ad_n;

void area_diag_camera(const float pos[3], const float forward[3]) {
    if (!__atomic_load_n(&ad.enabled, __ATOMIC_ACQUIRE)) return;
    for (int i = 0; i < 3; i++) if (!isfinite(pos[i]) || !isfinite(forward[i])) return;
    plat_mutex_lock(&ad_camera_lock);
    memcpy(ad_camera.pos, pos, 12); memcpy(ad_camera.forward, forward, 12);
    ad_camera.ns = plat_now_ns();
    plat_mutex_unlock(&ad_camera_lock);
}

void area_diag_day(Cpu *c) {
    if (!__atomic_load_n(&ad.enabled, __ATOMIC_ACQUIRE)) return;
    // frame_rate_day_host runs before the game advances this clock. The lifted
    // main+0x3cdf70 stores the per-update delta at +0x3c, adds it to +0x28 and
    // wraps +0x28 at 86400. +0x3c is NOT the absolute time of day.
    uint64_t obj = c->x[19];
    uint32_t seconds, flags;
    if (!rd(obj + 0x28, &seconds, 4) || !rd(obj + 8, &flags, 4) || seconds >= 86400) return;
    int target = __atomic_exchange_n(&ad_day_request, -1, __ATOMIC_ACQ_REL);
    if (target >= 0) {
        int ok = target < 86400 && !(flags & 0x200) && wr(obj + 0x28, &target, 4);
        __atomic_store_n(&ad_day_result, ok ? 1 : -1, __ATOMIC_RELEASE);
        if (ok) seconds = (uint32_t)target;
    }
    __atomic_store_n(&ad_day, (int)seconds, __ATOMIC_RELAXED);
    __atomic_store_n(&ad_day_flags, flags, __ATOMIC_RELAXED);
    __atomic_store_n(&ad_day_ns, plat_now_ns(), __ATOMIC_RELEASE);
}

static AdSample ad_sample(void) {
    AdSample s = {0};
    s.frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    s.ns = plat_now_ns(); s.world_us = frame_step_world_us();
    s.day = __atomic_load_n(&ad_day, __ATOMIC_RELAXED); s.phase = ad.phase;
    dbg_player_pos(s.player);
    plat_mutex_lock(&ad_camera_lock);
    memcpy(s.camera, ad_camera.pos, 12); memcpy(s.forward, ad_camera.forward, 12);
    plat_mutex_unlock(&ad_camera_lock);
    return s;
}

static void ad_marker(const char *name) {
    rt_log("area-diag: id %llu tag %s %s frame %llu world_us %lld qpc_ns %llu",
        (unsigned long long)ad.id, ad.tag, name,
        (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED),
        (long long)frame_step_world_us(), (unsigned long long)plat_now_ns());
}

static void ad_reply(int ok, const char *reason) {
    AdSample s = ad_sample(); char area[64] = "", buf[2500];
    text_get("Sequence_CurrentBanc", area);
    // Area IDs come from game data; retain JSON-safe identifier characters only.
    for (char *p = area; *p; p++) if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-') *p = '_';
    uint64_t cam_ns;
    plat_mutex_lock(&ad_camera_lock); cam_ns = ad_camera.ns; plat_mutex_unlock(&ad_camera_lock);
    uint64_t day_ns = __atomic_load_n(&ad_day_ns, __ATOMIC_ACQUIRE);
    int n = snprintf(buf, sizeof buf,
        "{\"id\":%llu,\"ok\":%s,\"reason\":\"%s\",\"frame\":%llu,\"world_us\":%lld,\"qpc_ns\":%llu,"
        "\"area\":\"%s\",\"player\":[%.6f,%.6f,%.6f],\"camera\":[%.6f,%.6f,%.6f],"
        "\"forward\":[%.8f,%.8f,%.8f],\"day_seconds\":%d,\"day_flags\":%u,"
        "\"camera_age_ms\":%.3f,\"day_age_ms\":%.3f,\"turn_degrees\":%.4f,\"samples\":%u}\n",
        (unsigned long long)ad.id, ok ? "true" : "false", reason,
        (unsigned long long)s.frame, (long long)s.world_us, (unsigned long long)s.ns, area,
        s.player[0], s.player[1], s.player[2], s.camera[0], s.camera[1], s.camera[2],
        s.forward[0], s.forward[1], s.forward[2], s.day, __atomic_load_n(&ad_day_flags, __ATOMIC_RELAXED),
        cam_ns ? (s.ns >= cam_ns ? (s.ns-cam_ns)/1e6 : 0) : 1e9,
        day_ns ? (s.ns >= day_ns ? (s.ns-day_ns)/1e6 : 0) : 1e9,
        ad.turn * 180 / 3.141592653589793, ad_n);
    if (n > 0 && (size_t)n < sizeof buf) plat_file_write_cached(ad.response, buf, (size_t)n);
    ad.mode = AD_IDLE; memset(ad.axes, 0, sizeof ad.axes); ad.buttons = 0;
}

static void ad_flush_samples(void) {
    char path[1200]; snprintf(path, sizeof path, "%s/route-%llu.tsv", ad.dir, (unsigned long long)ad.id);
    FILE *f = fopen(path, "wb");
    if (!f) { ad.failed = 1; return; }
    fprintf(f, "frame\tqpc_ns\tworld_us\tphase\tday\tpx\tpy\tpz\tcx\tcy\tcz\tfx\tfy\tfz\n");
    for (unsigned i = 0; i < ad_n; i++) {
        const AdSample *s = &ad_samples[i];
        fprintf(f, "%llu\t%llu\t%lld\t%d\t%d\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\t%.6f\t%.8f\t%.8f\t%.8f\n",
            (unsigned long long)s->frame, (unsigned long long)s->ns, (long long)s->world_us, s->phase, s->day,
            s->player[0], s->player[1], s->player[2], s->camera[0], s->camera[1], s->camera[2],
            s->forward[0], s->forward[1], s->forward[2]);
    }
    int error = ferror(f); if (fclose(f)) error = 1;
    if (error) ad.failed = 1;
}

static double ad_angle(double x) {
    while (x > 3.141592653589793) x -= 6.283185307179586;
    while (x < -3.141592653589793) x += 6.283185307179586;
    return x;
}

static int ad_camera_fresh(uint64_t now) {
    uint64_t ns;
    plat_mutex_lock(&ad_camera_lock); ns = ad_camera.ns; plat_mutex_unlock(&ad_camera_lock);
    return ns && (now < ns || now - ns < 250000000ull);
}

static void area_diag_tick(void) {
    uint64_t now = plat_now_ns();
    if (!ad.init) {
        ad.init = 1;
        const char *dir = cfg_get("NX2NAVI_AREA_DIAGNOSTIC");
        if (!dir || !*dir || !strcmp(dir, "0") || strlen(dir) >= sizeof ad.dir || !RT_V111) return;
        snprintf(ad.dir, sizeof ad.dir, "%s", dir);
        snprintf(ad.command, sizeof ad.command, "%s/command.txt", dir);
        snprintf(ad.response, sizeof ad.response, "%s/response.json", dir);
        ad_samples = calloc(AD_SAMPLES, sizeof *ad_samples);
        if (!ad_samples) return;
        __atomic_store_n(&ad.enabled, 1, __ATOMIC_RELEASE);
        dbg_flags_refresh(); dbg_names(NULL);
        rt_log("area-diag: LOCAL DIAGNOSTIC ONLY; command directory %s; no cache reset", dir);
    }
    if (!ad.enabled) return;
    if (ad.mode != AD_IDLE) {
        if (now > ad.deadline) {
            ad_marker("timeout");
            if (ad.mode == AD_MEASURE) ad_flush_samples();
            __atomic_store_n(&ad_day_request, -1, __ATOMIC_RELEASE);
            ad_reply(0, "timeout"); return;
        }
        if (ad.mode == AD_WARP && !dbg_busy()) {
            char area[64] = "";
            int ok = text_get("Sequence_CurrentBanc", area) && !strcmp(area, ad.requested_area) &&
                     !strcmp(warp.pos, ad.requested_pos) && warp.tries == 0 && !strncmp(status, "Arrived", 7);
            ad_reply(ok, ok ? "arrived" : "warp_failed_or_fallback");
        } else if (ad.mode == AD_DAY && __atomic_load_n(&ad_day_result, __ATOMIC_ACQUIRE)) {
            ad_reply(__atomic_load_n(&ad_day_result, __ATOMIC_RELAXED) == 1, "day_applied");
        } else if (ad.mode == AD_PAD && frame_step_world_us() - ad.start_us >= ad.duration_us) {
            ad_reply(1, "pad_complete");
        } else if (ad.mode == AD_CLOCK) {
            int day = __atomic_load_n(&ad_day, __ATOMIC_RELAXED);
            int delta = day < 0 ? -9999 : (day - ad.measure_day + 129600) % 86400 - 43200;
            if (delta >= 0) {
                if (delta > 6) { ad_reply(0, "clock_start_missed"); return; }
                ad.start_us = frame_step_world_us(); ad.begin_ns = now;
                ad.mode = AD_MEASURE; ad.deadline = now + 90000000000ull;
                ad_marker("movement-start");
            }
        }
        // No command-file polling, resource census or output-file writes during a
        // scored route. Pad/camera control is bounded by the deadlines above.
        return;
    }
    if (now < ad.poll_at) return;
    ad.poll_at = now + 50000000ull;
    FILE *f = fopen(ad.command, "rb"); if (!f) return;
    char line[1400], verb[32], extra; unsigned long long id;
    int got = fgets(line, sizeof line, f) != NULL; fclose(f);
    int off = 0;
    if (!got || sscanf(line, "%llu %31s%n", &id, verb, &off) != 2 || id <= ad.id) return;
    ad.id = id; ad.phase = 0; ad.failed = 0; ad.deadline = now + 120000000000ull;
    const char *args = line + off;
    if (!strcmp(verb, "status")) { ad_reply(1, "status"); return; }
    if (!strcmp(verb, "quit")) {
        extern void gfx_window_request_close(void);
        ad_reply(1, "closing"); gfx_window_request_close(); return;
    }
    if (!strcmp(verb, "places")) {
        if (dbg_names(NULL) != 2) { ad_reply(0, "places_not_ready"); return; }
        char path[1200]; snprintf(path, sizeof path, "%s/places.tsv", ad.dir);
        f = fopen(path, "wb"); if (!f) { ad_reply(0, "write_failed"); return; }
        fprintf(f, "area\tstart\thas_xyz\tx\ty\tz\n");
        for (int i = 0; i < dbg_places(); i++) fprintf(f, "%s\t%s\t%d\t%.6f\t%.6f\t%.6f\n",
            places[i].area, places[i].pos, places[i].has_xyz, places[i].xyz[0], places[i].xyz[1], places[i].xyz[2]);
        int bad = ferror(f); if (fclose(f)) bad = 1; ad_reply(!bad, "places"); return;
    }
    if (!strcmp(verb, "resources")) {
        uint64_t counts[12], used = 0, budget = 0; double proc, committed, limit;
        area_diag_texture_counts(counts); vk_mem_vram_live(&used, &budget);
        plat_commit_info(&proc, &committed, &limit);
        char path[1200]; snprintf(path, sizeof path, "%s/resources-%llu.tsv", ad.dir, id);
        f = fopen(path, "wb"); if (!f) { ad_reply(0, "write_failed"); return; }
        fprintf(f, "frame\timages\treleased\treleased_bytes\tretiring\tretiring_bytes\tuploads\treuploads\tdrops\tholds\treuse_keys\tpool_slots\tsubmit_epoch\tvram_used\tvram_budget\tprocess_commit_mb\tsystem_commit_mb\tcommit_limit_mb\n%llu",
            (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
        for (int i = 0; i < 12; i++) fprintf(f, "\t%llu", (unsigned long long)counts[i]);
        fprintf(f, "\t%llu\t%llu\t%.3f\t%.3f\t%.3f\n", (unsigned long long)used, (unsigned long long)budget, proc, committed, limit);
        int bad = ferror(f); if (fclose(f)) bad = 1; ad_reply(!bad, "resources"); return;
    }
    if (!player() || frame_step_world_us() < 0 || dbg_busy() || fc.on || route.on) {
        ad_reply(0, "not_ready_or_other_debug_control"); return;
    }
    if (!strcmp(verb, "warp")) {
        if (sscanf(args, "%63s %63s %c", ad.requested_area, ad.requested_pos, &extra) != 2 ||
            dbg_names(NULL) != 2 || !place_listed(ad.requested_area, ad.requested_pos)) {
            ad_reply(0, "unknown_exact_destination"); return;
        }
        dbg_warp(ad.requested_area, ad.requested_pos); ad.mode = AD_WARP; return;
    }
    if (!strcmp(verb, "day")) {
        int target;
        if (sscanf(args, "%d %c", &target, &extra) != 1 || target < 0 || target >= 86400 ||
            now - __atomic_load_n(&ad_day_ns, __ATOMIC_ACQUIRE) > 1000000000ull) {
            ad_reply(0, "invalid_day_or_missing_clock_hook"); return;
        }
        __atomic_store_n(&ad_day_result, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&ad_day_request, target, __ATOMIC_RELEASE); ad.mode = AD_DAY; return;
    }
    if (!strcmp(verb, "pad")) {
        int ms; unsigned long long buttons;
        if (sscanf(args, "%d %d %d %d %llu %d %c", &ad.axes[0], &ad.axes[1], &ad.axes[2], &ad.axes[3], &buttons, &ms, &extra) != 6 ||
            ms < 1 || ms > 60000 || buttons > 65535) { ad_reply(0, "invalid_pad"); return; }
        for (int i = 0; i < 4; i++) if (ad.axes[i] < -32767 || ad.axes[i] > 32767) { ad_reply(0, "invalid_axis"); return; }
        ad.buttons = buttons; ad.duration_us = (int64_t)ms * 1000; ad.start_us = frame_step_world_us();
        ad.mode = AD_PAD; ad.deadline = now + (uint64_t)ms * 4000000ull + 10000000000ull; return;
    }
    if (!strcmp(verb, "align")) {
        if (sscanf(args, "%f %f %f %f %f %f %f %f %f %c", &ad.target[0], &ad.target[1], &ad.target[2],
            &ad.target_camera[0], &ad.target_camera[1], &ad.target_camera[2],
            &ad.target_forward[0], &ad.target_forward[1], &ad.target_forward[2], &extra) != 9) {
            ad_reply(0, "invalid_alignment"); return;
        }
        for (int i = 0; i < 3; i++) if (!isfinite(ad.target[i]) || !isfinite(ad.target_camera[i]) || !isfinite(ad.target_forward[i])) {
            ad_reply(0, "nonfinite_alignment"); return;
        }
        ad.stable_at = 0; ad.mode = AD_ALIGN; return;
    }
    if (!strcmp(verb, "measure")) {
        if (sscanf(args, "%63s %d %c", ad.tag, &ad.measure_day, &extra) != 2 || ad.measure_day < 0 ||
            ad.measure_day >= 86400 || !ad_camera_fresh(now)) { ad_reply(0, "invalid_measurement"); return; }
        for (char *p = ad.tag; *p; p++) if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_') { ad_reply(0, "invalid_tag"); return; }
        ad_n = 0; ad.turn = 0; ad.phase = 0; ad.start_us = frame_step_world_us(); ad.begin_ns = now;
        ad.last_frame = UINT64_MAX; ad.mode = AD_CLOCK; ad.deadline = now + 10000000000ull;
        return;
    }
    ad_reply(0, "unknown_command");
}

void area_diag_pad(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    if (!ad.enabled || frame_step_world_us() < 0) return;
    *buttons = 0; *lx = *ly = *rx = *ry = 0;
    if (ad.mode == AD_PAD) {
        *buttons = ad.buttons; *lx = ad.axes[0]; *ly = ad.axes[1]; *rx = ad.axes[2]; *ry = ad.axes[3]; return;
    }
    if (ad.mode != AD_ALIGN && ad.mode != AD_MEASURE) return;
    AdSample s = ad_sample();
    if (!ad_camera_fresh(s.ns) || s.world_us < 0) { ad.failed = 1; ad_marker("invalid-camera");
        if (ad.mode == AD_MEASURE) ad_flush_samples(); ad_reply(0, "missing_camera"); return; }
    double yaw = atan2(s.forward[0], s.forward[2]);
    if (ad.mode == AD_ALIGN) {
        double tx = ad.target[0], tz = ad.target[2];
        double horizontal = hypot(ad.target_forward[0], ad.target_forward[2]);
        if (horizontal < 0.1) { ad_reply(0, "vertical_reference_camera"); return; }
        // Approach the final point from behind the reference view. This establishes
        // Link's facing through ordinary movement before the camera alignment gate.
        if (ad.phase == 0) { tx -= ad.target_forward[0]/horizontal; tz -= ad.target_forward[2]/horizontal; }
        double dx = tx - s.player[0], dz = tz - s.player[2], dist = hypot(dx, dz);
        if (dist > 50 || fabs(s.player[1]-ad.target[1]) > 5) { ad_reply(0, "return_entrance_too_far"); return; }
        if (dist > 0.12) {
            // Walk through the game's own movement/physics. Never overwrite an actor transform.
            double x = -cos(yaw)*dx + sin(yaw)*dz, y = sin(yaw)*dx + cos(yaw)*dz;
            double mag = dist > 2 ? 26000 : dist > 0.5 ? 17000 : 11000;
            *lx = (int32_t)(mag*x/dist); *ly = (int32_t)(mag*y/dist); ad.stable_at = 0; return;
        }
        if (ad.phase == 0) { ad.phase = 1; return; }
        double ye = ad_angle(atan2(ad.target_forward[0], ad.target_forward[2]) - yaw);
        double pe = asin(fmax(-1, fmin(1, ad.target_forward[1]))) - asin(fmax(-1, fmin(1, s.forward[1])));
        // Corrections are ordinary stick input. Incorrect polarity/deadzone fails the
        // bounded alignment gate rather than enabling a special rendering camera.
        if (fabs(ye) > 0.004) *rx = ye > 0 ? -10000 : 10000;
        if (fabs(pe) > 0.004) *ry = pe > 0 ? 10000 : -10000;
        double ce = 0;
        for (int i = 0; i < 3; i++) ce += (s.camera[i]-ad.target_camera[i])*(s.camera[i]-ad.target_camera[i]);
        if (*rx || *ry || fabs(s.player[1]-ad.target[1]) > 0.15 || ce > 0.25*0.25) { ad.stable_at = 0; return; }
        if (!ad.stable_at) ad.stable_at = s.ns;
        if (s.ns - ad.stable_at >= 500000000ull) ad_reply(1, "alignment_verified");
        return;
    }
    if (s.frame != ad.last_frame) {
        if (ad_n == AD_SAMPLES) { ad.failed = 1; ad_flush_samples(); ad_reply(0, "sample_buffer_full"); return; }
        ad_samples[ad_n++] = s; ad.last_frame = s.frame;
    }
    int64_t elapsed = s.world_us - ad.start_us;
    if (ad.phase == 0) {
        if (elapsed < 15000000) { *ly = 32767; return; }
        ad.phase = 1; ad_marker("walk-end");
    }
    if (ad.phase == 1) {
        if (elapsed < 15500000) return;
        ad.phase = 2; ad.heading = yaw; ad.turn = 0; ad_marker("turn-start");
    }
    if (ad.phase == 2) {
        double step = ad_angle(yaw - ad.heading); ad.heading = yaw;
        if (fabs(step) > 0.6) { ad.failed = 1; ad_marker("camera-jump"); ad_flush_samples(); ad_reply(0, "camera_jump"); return; }
        ad.turn += step;
        if (ad.turn > 0.25 || elapsed > 33500000) { ad.failed = 1; ad_marker("turn-failed"); ad_flush_samples(); ad_reply(0, "rotation_failed"); return; }
        if (ad.turn > -6.248278722) { *rx = 32767; return; } // 358 degrees; stop within the historical 360-degree tolerance.
        ad.phase = 3; ad_marker("movement-end");
        area_diag_flight_trigger();
        ad_flush_samples(); ad_reply(!ad.failed, ad.failed ? "write_failed" : "measurement_complete");
    }
}
