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

_Static_assert(sizeof(RouteCadenceHeader) == 24 && sizeof(RouteCadenceApp) == 96 &&
               sizeof(RouteCadenceDelivery) == 32, "route cadence layout");
int route_cadence_on;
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
    route_cadence_on = 1;
}

void route_cadence_add(unsigned kind, uint64_t value) {
    __atomic_add_fetch(&route_cadence_work[kind], value, __ATOMIC_RELAXED);
}

static void route_cadence_present(uint64_t frame, uint64_t now) {
    const int64_t world = frame_step_world_us();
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
    for (unsigned i = 0; i < CAD_COUNTERS; i++) row->work[i] = __atomic_exchange_n(&route_cadence_work[i], 0, __ATOMIC_RELAXED);
}

void route_cadence_delivery(uint64_t frame, uint64_t now, int shown, uint32_t width, uint32_t height) {
    if (__atomic_load_n(&route_cadence_closed, __ATOMIC_ACQUIRE)) return;
    const uint32_t at = __atomic_load_n(&route_cadence_deliveries, __ATOMIC_RELAXED);
    if (at == CAD_CAPACITY) {
        __atomic_store_n(&route_cadence_overflow, 1, __ATOMIC_RELAXED);
        return;
    }
    route_cadence_delivery_rows[at] = (RouteCadenceDelivery){frame, now, shown != 0, width, height, 0};
    __atomic_store_n(&route_cadence_deliveries, at + 1, __ATOMIC_RELEASE);
}

static void route_cadence_write(void) {
    if (!route_cadence_on || __atomic_exchange_n(&route_cadence_closed, 1, __ATOMIC_ACQ_REL)) return;
    const RouteCadenceHeader header = {"NX2CAD1", route_cadence_apps,
        __atomic_load_n(&route_cadence_deliveries, __ATOMIC_ACQUIRE),
        __atomic_load_n(&route_cadence_overflow, __ATOMIC_RELAXED), 0};
    FILE *out = fopen(route_cadence_path, "wb");
    if (!out) {
        rt_log("route cadence: cannot open output");
        return;
    }
    const int complete = fwrite(&header, sizeof header, 1, out) == 1 &&
        fwrite(route_cadence_app_rows, sizeof *route_cadence_app_rows, header.app, out) == header.app &&
        fwrite(route_cadence_delivery_rows, sizeof *route_cadence_delivery_rows, header.deliveries, out) == header.deliveries;
    const int closed = !fclose(out);
    rt_log("route cadence: app=%u delivery=%u overflow=%u complete=%d", header.app, header.deliveries,
           header.overflow, complete && closed);
}
