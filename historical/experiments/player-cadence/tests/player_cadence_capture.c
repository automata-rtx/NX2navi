#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { RT_TRACE_PERF = 1 };

static uint64_t time_ns;
static int64_t world = -1;
static int rt_trace;
static struct { uint64_t frames; } gfx_counters;
static int rich;
static const char *output;
static uint64_t kern_now_ns(void) { return ++time_ns; }
static uint64_t plat_thread_id(void) { return 1; }
static uint64_t perf_gpu_busy_total(void) { return 0; }
static int64_t frame_step_world_us(void) { return world; }
static int cfg_bool(const char *name) { (void)name; return 0; }
static const char *cfg_get(const char *name) {
    if (!strcmp(name, rich ? "NX2NAVI_ROUTE_CADENCE" : "NX2NAVI_PLAYER_CADENCE")) return output;
    return NULL;
}
#define rt_log(...) ((void)printf(__VA_ARGS__), (void)puts(""))
#include "../source/runtime/route_cadence.inc"

int main(int argc, char **argv) {
    assert(argc == 3);
    rich = !strcmp(argv[1], "rich");
    rt_trace = rich ? RT_TRACE_PERF : 0;
    output = argv[2];
    route_cadence_start();
    assert(route_cadence_on == rich && route_player_cadence_on == !rich);
    assert(!route_cadence_wait_on && !route_cadence_gpu && !route_cadence_work_capture);
    if (rich) {
        route_cadence_present(19, 1000);
        world = 5000000;
        route_cadence_present(20, 2000);
        route_cadence_present(21, 3000);
    } else {
        route_player_cadence_present(19, 1000, 1, 1);
        world = 5000000;
        route_cadence_scene(1700, 700);
        route_cadence_scene(2304, 960);
        route_player_cadence_present(20, 2000, 23, 17);
        route_player_cadence_present(21, 3000, 0, 0);
        assert(route_player_cadence_app_rows[0].pipeline_ns == 23);
        assert(route_player_cadence_app_rows[0].translation_ns == 17);
        assert(route_player_cadence_app_rows[0].scene_width == 2304);
        assert(route_player_cadence_app_rows[1].scene_width == 0);
        assert(route_cadence_work[CAD_SCENE_MATCHES] == 0);
    }
    route_cadence_delivery(20, 2100, 1, 3440, 1440, 97);
    route_cadence_skip(21, 3, 2);
    assert(route_cadence_apps == 2 && route_cadence_deliveries == 1 && route_skip_count == 1);
    route_cadence_write();
    FILE *f = fopen(output, "rb");
    assert(f);
    RouteCadenceHeader head;
    assert(fread(&head, sizeof head, 1, f) == 1);
    assert(!memcmp(head.magic, rich ? "NX2CAD7" : "NX2LIT1", sizeof head.magic));
    assert(head.app == 2 && head.deliveries == 1 && !head.reserved && !head.overflow);
    assert(fseek(f, 2 * (rich ? sizeof(RouteCadenceApp) : sizeof(RoutePlayerCadenceApp)), SEEK_CUR) == 0);
    RouteCadenceDelivery delivery;
    assert(fread(&delivery, sizeof delivery, 1, f) == 1 && delivery.frame == 20 && delivery.flip_ns == 2100);
    assert(delivery.shown && delivery.reserved == 97 && fgetc(f) == EOF);
    assert(!fclose(f));
    return 0;
}
