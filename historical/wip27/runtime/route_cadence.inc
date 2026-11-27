#include "route_cadence.h"

enum { CAD_CAPACITY = 65536 };
typedef struct {
    uint64_t frame, present_ns;
    int64_t world_us;
    uint64_t gpu_total_ns, work[CAD_COUNTERS];
} RouteCadenceApp;
typedef struct {
    uint64_t frame, present_ns;
    int64_t world_us;
    uint64_t pipeline_ns, translation_ns;
    uint32_t scene_width, scene_height;
} RoutePlayerCadenceApp;
typedef struct {
    uint64_t frame, flip_ns;
    uint32_t shown, width, height, reserved;
} RouteCadenceDelivery;
typedef struct {
    char magic[8];
    uint32_t app, deliveries, overflow, reserved;
} RouteCadenceHeader;

_Static_assert(sizeof(RouteCadenceHeader) == 24 && sizeof(RouteCadenceApp) == 704 &&
               sizeof(RoutePlayerCadenceApp) == 48 &&
               sizeof(RouteCadenceDelivery) == 32, "route cadence layout");
int route_cadence_on, route_cadence_gpu, route_cadence_work_capture;
int route_player_cadence_on;
enum { CAD_WORK_LIMIT = 4096 };
typedef struct { uint64_t frame, kind, a, b, c; } RouteCadenceEvent;
static uint32_t route_cadence_events;
static RouteCadenceEvent route_cadence_event_rows[CAD_WORK_LIMIT];

void route_cadence_event(unsigned kind, uint64_t a, uint64_t b, uint64_t c) {
    if (route_cadence_events == CAD_WORK_LIMIT) return;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame % 32 != 13) return;
    // Callers are serialized by the texture lock. Spread the bounded record over the route.
    static uint64_t last;
    static unsigned count[2];
    if (last != frame) last = frame, count[0] = count[1] = 0;
    const unsigned is_cell = kind == CAD_TABLE_CELLS;
    if (count[is_cell] >= 16) return;
    ++count[is_cell];
    route_cadence_event_rows[route_cadence_events++] = (RouteCadenceEvent){frame, kind, a, b, c};
}
static const char *route_cadence_path;
typedef struct { uint64_t frame; uint32_t reason, pending_draws; } RouteSkippedPresent;
_Static_assert(sizeof(RouteSkippedPresent) == 16, "skipped present record layout");
enum { CAD_SKIP_CAPACITY = 8192 };
static RouteSkippedPresent route_skips[CAD_SKIP_CAPACITY];
static uint32_t route_skip_count;

// A single ordered present producer records decisions made before a job reaches the presentation thread.
void route_cadence_skip(uint64_t frame, unsigned reason, uint32_t pending_draws) {
    uint32_t i = __atomic_load_n(&route_skip_count, __ATOMIC_RELAXED);
    if (i < CAD_SKIP_CAPACITY) route_skips[i] = (RouteSkippedPresent){frame, reason, pending_draws};
    __atomic_store_n(&route_skip_count, i + 1, __ATOMIC_RELEASE);
}

static void route_skip_write(void) {
    size_t size = strlen(route_cadence_path) + sizeof ".skips";
    char *path = malloc(size);
    if (!path) { rt_log("route skip capture: allocation failed"); return; }
    snprintf(path, size, "%s.skips", route_cadence_path);
    FILE *file = fopen(path, "wb");
    free(path);
    if (!file) { rt_log("route skip capture: open failed"); return; }
    uint32_t seen = __atomic_load_n(&route_skip_count, __ATOMIC_ACQUIRE);
    uint32_t n = seen < CAD_SKIP_CAPACITY ? seen : CAD_SKIP_CAPACITY;
    struct { char magic[8]; uint32_t seen, saved; } header = {"NX2SKP1", seen, n};
    int ok = fwrite(&header, sizeof header, 1, file) == 1 && fwrite(route_skips, sizeof *route_skips, n, file) == n;
    if (fclose(file) || !ok) rt_log("route skip capture: incomplete");
}
static uint32_t route_cadence_closed, route_cadence_overflow, route_cadence_apps, route_cadence_deliveries;
static uint64_t route_cadence_work[CAD_COUNTERS];
static RouteCadenceApp *route_cadence_app_rows;
static RoutePlayerCadenceApp *route_player_cadence_app_rows;
static RouteCadenceDelivery *route_cadence_delivery_rows;

enum { CAD_WAIT_CAPACITY = 8192 };
typedef struct { uint64_t frame, thread, role, begin, end, fence, point, handed, done; } RouteWaitRecord;
_Static_assert(sizeof(RouteWaitRecord) == 72, "route wait record layout");
static RouteWaitRecord route_wait_rows[CAD_WAIT_CAPACITY];
static uint8_t route_wait_ready[CAD_WAIT_CAPACITY];
static uint32_t route_wait_n, route_wait_closed;
static const char *route_cadence_wait_path;
int route_cadence_wait_on;

static void route_cadence_wait_append(RouteWaitRecord record) {
    if (__atomic_load_n(&route_wait_closed, __ATOMIC_ACQUIRE)) return;
    const uint32_t at = __atomic_fetch_add(&route_wait_n, 1, __ATOMIC_RELAXED);
    if (at >= CAD_WAIT_CAPACITY) return;
    route_wait_rows[at] = record;
    __atomic_store_n(&route_wait_ready[at], 1, __ATOMIC_RELEASE);
}

void route_cadence_wait_record(unsigned role, uint64_t began, uint64_t fence,
                               uint64_t point, uint64_t handed, uint64_t done) {
    if (!began) return;
    const uint64_t now = kern_now_ns();
    if (now < began || now - began < UINT64_C(2000000)) return;
    const uint64_t app = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    route_cadence_wait_append((RouteWaitRecord){app, plat_thread_id(), role, began, now,
        fence, point, handed, done});
}

void route_cadence_present_fence(uint64_t app, uint64_t finished, uint64_t fence, uint64_t preassigned) {
    if (!route_cadence_wait_on) return;
    route_cadence_wait_append((RouteWaitRecord){app, plat_thread_id(), CAD_WAIT_PRESENT,
        finished, finished, fence, preassigned, 0, 0});
}

static void route_cadence_wait_write(void) {
    if (!route_cadence_wait_on || __atomic_exchange_n(&route_wait_closed, 1, __ATOMIC_ACQ_REL)) return;
    const uint32_t seen = __atomic_load_n(&route_wait_n, __ATOMIC_ACQUIRE);
    const uint32_t limit = seen < CAD_WAIT_CAPACITY ? seen : CAD_WAIT_CAPACITY;
    FILE *out = fopen(route_cadence_wait_path, "wb");
    if (!out) { rt_log("route waits: cannot open capture"); return; }
    const struct { char magic[8]; uint32_t attempted, stored; } header = {"NX2WAIT", seen, limit};
    int complete = fwrite(&header, sizeof header, 1, out) == 1;
    for (uint32_t i = 0; complete && i < limit; ++i) {
        if (!__atomic_load_n(&route_wait_ready[i], __ATOMIC_ACQUIRE)) complete = 0;
        else complete = fwrite(&route_wait_rows[i], sizeof route_wait_rows[i], 1, out) == 1;
    }
    const int closed = !fclose(out);
    rt_log("route waits: attempted=%u stored=%u complete=%d", seen, limit, complete && closed);
}

static void route_cadence_start(void) {
    route_cadence_path = cfg_get("NX2NAVI_ROUTE_CADENCE");
    const char *player_path = cfg_get("NX2NAVI_PLAYER_CADENCE");
    const int rich = route_cadence_path && *route_cadence_path;
    const int player = player_path && *player_path;
    if (!rich && !player) return;
    if (!rich && (rt_trace & RT_TRACE_PERF)) {
        rt_log("player cadence: turn off performance tracing to record this mode");
        return;
    }
    if (!rich) {
        route_cadence_path = player_path;
        route_player_cadence_app_rows = calloc(CAD_CAPACITY, sizeof *route_player_cadence_app_rows);
    }
    else {
        route_cadence_app_rows = calloc(CAD_CAPACITY, sizeof *route_cadence_app_rows);
    }
    route_cadence_delivery_rows = calloc(CAD_CAPACITY, sizeof *route_cadence_delivery_rows);
    if ((!route_cadence_app_rows && !route_player_cadence_app_rows) || !route_cadence_delivery_rows) {
        rt_log("route cadence: recorder allocation failed");
        return;
    }
    if (!rich) {
        route_player_cadence_on = 1;
        return;
    }
    uint64_t min = UINT64_MAX;
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t start = kern_now_ns();
        uint64_t elapsed = kern_now_ns() - start;
        if (elapsed && elapsed < min) min = elapsed;
    }
    rt_log("route cadence: adjacent clock read minimum positive ns=%llu",
           (unsigned long long)(min == UINT64_MAX ? 0 : min));
    route_cadence_gpu = cfg_bool("NX2NAVI_ROUTE_CADENCE_GPU");
    route_cadence_work_capture = cfg_bool("NX2NAVI_ROUTE_CADENCE_WORK");
    route_cadence_wait_path = cfg_get("NX2NAVI_ROUTE_CADENCE_WAITS");
    route_cadence_wait_on = route_cadence_wait_path && *route_cadence_wait_path;
    route_cadence_on = 1;
}

void route_cadence_add(unsigned kind, uint64_t value) {
    __atomic_add_fetch(&route_cadence_work[kind], value, __ATOMIC_RELAXED);
}

static _Thread_local CadenceScope *cadence_scope;
static uint64_t cadence_scene_extent;

void route_cadence_scope_begin(CadenceScope *scope, unsigned kind) {
    *scope = (CadenceScope){cadence_scope, kern_now_ns(), 0, kind};
    cadence_scope = scope;
}

void route_cadence_scope_end(CadenceScope *scope) {
    if (!scope->started) return;
    const uint64_t elapsed = kern_now_ns() - scope->started;
    cadence_scope = scope->parent;
    if (scope->parent) scope->parent->children += elapsed;
    route_cadence_add(scope->kind, elapsed >= scope->children ? elapsed - scope->children : 0);
    route_cadence_add(scope->kind - CAD_NAMED_PLAN_NS + CAD_NAMED_PLAN_CALLS, 1);
}

void route_cadence_scene(uint32_t width, uint32_t height) {
    const uint64_t size = ((uint64_t)width << 32) | height;
    if (route_cadence_on) route_cadence_add(CAD_SCENE_MATCHES, 1);
    if (size > cadence_scene_extent) cadence_scene_extent = size;
}

static void route_player_cadence_present(uint64_t frame, uint64_t now, uint64_t pipeline_ns, uint64_t translation_ns) {
    const int64_t world = frame_step_world_us();
    const uint64_t scene = cadence_scene_extent;
    cadence_scene_extent = 0;
    if (world < 0) return;
    if (route_cadence_apps == CAD_CAPACITY) {
        __atomic_store_n(&route_cadence_overflow, 1, __ATOMIC_RELAXED);
        return;
    }
    route_player_cadence_app_rows[route_cadence_apps++] = (RoutePlayerCadenceApp){
        frame, now, world, pipeline_ns, translation_ns, (uint32_t)(scene >> 32), (uint32_t)scene,
    };
}

static void route_cadence_present(uint64_t frame, uint64_t now) {
    const int64_t world = frame_step_world_us();
    const uint64_t scene = cadence_scene_extent;
    cadence_scene_extent = 0;
    if (world < 0) {
        for (unsigned i = 0; i < CAD_COUNTERS; i++) __atomic_exchange_n(&route_cadence_work[i], 0, __ATOMIC_RELAXED);
        return;
    }
    if (route_cadence_apps == CAD_CAPACITY) {
        __atomic_store_n(&route_cadence_overflow, 1, __ATOMIC_RELAXED);
        return;
    }
    RouteCadenceApp *row = &route_cadence_app_rows[route_cadence_apps++];
    *row = (RouteCadenceApp){frame, now, world, perf_gpu_busy_total(), {0}};
    for (unsigned i = 0; i < CAD_SCENE_WIDTH; i++) row->work[i] = __atomic_exchange_n(&route_cadence_work[i], 0, __ATOMIC_RELAXED);
    row->work[CAD_SCENE_WIDTH] = scene >> 32;
    row->work[CAD_SCENE_HEIGHT] = (uint32_t)scene;
}

void route_cadence_delivery(uint64_t frame, uint64_t now, int shown, uint32_t width, uint32_t height, uint32_t source_format) {
    if (__atomic_load_n(&route_cadence_closed, __ATOMIC_ACQUIRE)) return;
    const uint32_t at = __atomic_load_n(&route_cadence_deliveries, __ATOMIC_RELAXED);
    if (at == CAD_CAPACITY) {
        __atomic_store_n(&route_cadence_overflow, 1, __ATOMIC_RELAXED);
        return;
    }
    route_cadence_delivery_rows[at] = (RouteCadenceDelivery){frame, now, shown != 0, width, height, source_format};
    __atomic_store_n(&route_cadence_deliveries, at + 1, __ATOMIC_RELEASE);
}

static void route_cadence_write(void) {
    route_cadence_wait_write();
    if (!route_cadence_recording() || __atomic_exchange_n(&route_cadence_closed, 1, __ATOMIC_ACQ_REL)) return;
    route_skip_write();
    RouteCadenceHeader header = {"NX2CAD7", route_cadence_apps,
        __atomic_load_n(&route_cadence_deliveries, __ATOMIC_ACQUIRE),
        __atomic_load_n(&route_cadence_overflow, __ATOMIC_RELAXED), route_cadence_events};
    const void *apps = route_cadence_app_rows;
    size_t app_size = sizeof *route_cadence_app_rows;
    if (route_player_cadence_on) {
        memcpy(header.magic, "NX2LIT1", sizeof header.magic);
        apps = route_player_cadence_app_rows;
        app_size = sizeof *route_player_cadence_app_rows;
    }
    FILE *out = fopen(route_cadence_path, "wb");
    if (!out) {
        rt_log("route cadence: cannot open output");
        return;
    }
    const int complete = fwrite(&header, sizeof header, 1, out) == 1 &&
        fwrite(apps, app_size, header.app, out) == header.app &&
        fwrite(route_cadence_delivery_rows, sizeof *route_cadence_delivery_rows, header.deliveries, out) == header.deliveries &&
        fwrite(route_cadence_event_rows, sizeof *route_cadence_event_rows, header.reserved, out) == header.reserved;
    const int closed = !fclose(out);
    rt_log("%s cadence: app=%u delivery=%u overflow=%u complete=%d",
           route_player_cadence_on ? "player" : "route", header.app, header.deliveries,
           header.overflow, complete && closed);
}
