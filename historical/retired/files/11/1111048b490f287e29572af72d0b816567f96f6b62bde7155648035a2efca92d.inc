#include "route_cadence.h"

enum { CAD_CAPACITY = 65536 };
typedef struct {
    uint64_t frame, present_ns;
    int64_t world_us;
    uint64_t gpu_total_ns, work[CAD_COUNTERS];
} RouteCadenceApp;
typedef struct {
    uint64_t frame, flip_ns;
    uint32_t shown, width, height, reserved;
} RouteCadenceDelivery;
typedef struct {
    char magic[8];
    uint32_t app, deliveries, overflow, reserved;
} RouteCadenceHeader;

_Static_assert(sizeof(RouteCadenceHeader) == 24 && sizeof(RouteCadenceApp) == 504 &&
               sizeof(RouteCadenceDelivery) == 32, "route cadence layout");
int route_cadence_on, route_cadence_gpu, route_cadence_work_capture;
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
    static unsigned count;
    if (last != frame) last = frame, count = 0;
    if (count >= 64) return;
    ++count;
    route_cadence_event_rows[route_cadence_events++] = (RouteCadenceEvent){frame, kind, a, b, c};
}
static const char *route_cadence_path;
static uint32_t route_cadence_closed, route_cadence_overflow, route_cadence_apps, route_cadence_deliveries;
static uint64_t route_cadence_work[CAD_COUNTERS];
static RouteCadenceApp *route_cadence_app_rows;
static RouteCadenceDelivery *route_cadence_delivery_rows;

static void route_cadence_start(void) {
    route_cadence_path = cfg_get("NX2NAVI_ROUTE_CADENCE");
    if (!route_cadence_path || !*route_cadence_path) return;
    route_cadence_app_rows = calloc(CAD_CAPACITY, sizeof *route_cadence_app_rows);
    route_cadence_delivery_rows = calloc(CAD_CAPACITY, sizeof *route_cadence_delivery_rows);
    if (!route_cadence_app_rows || !route_cadence_delivery_rows) {
        rt_log("route cadence: recorder allocation failed");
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
    route_cadence_add(CAD_SCENE_MATCHES, 1);
    if (size > cadence_scene_extent) cadence_scene_extent = size;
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
    if (!route_cadence_on || __atomic_exchange_n(&route_cadence_closed, 1, __ATOMIC_ACQ_REL)) return;
    const RouteCadenceHeader header = {"NX2CAD4", route_cadence_apps,
        __atomic_load_n(&route_cadence_deliveries, __ATOMIC_ACQUIRE),
        __atomic_load_n(&route_cadence_overflow, __ATOMIC_RELAXED), route_cadence_events};
    FILE *out = fopen(route_cadence_path, "wb");
    if (!out) {
        rt_log("route cadence: cannot open output");
        return;
    }
    const int complete = fwrite(&header, sizeof header, 1, out) == 1 &&
        fwrite(route_cadence_app_rows, sizeof *route_cadence_app_rows, header.app, out) == header.app &&
        fwrite(route_cadence_delivery_rows, sizeof *route_cadence_delivery_rows, header.deliveries, out) == header.deliveries &&
        fwrite(route_cadence_event_rows, sizeof *route_cadence_event_rows, header.reserved, out) == header.reserved;
    const int closed = !fclose(out);
    rt_log("route cadence: app=%u delivery=%u overflow=%u complete=%d", header.app, header.deliveries,
           header.overflow, complete && closed);
}
