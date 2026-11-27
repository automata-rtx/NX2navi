"""Apply independent flush, prefix-cause, and bounded wait joins to a future composed lane."""
import argparse
from pathlib import Path


cli = argparse.ArgumentParser(description=__doc__)
cli.add_argument("runtime", type=Path)
args = cli.parse_args()
lane = args.runtime


def edit(name, replacements):
    path = lane / name
    data = path.read_text(encoding="utf-8")
    for a,b in replacements:
        if data.count(a) != 1:
            raise ValueError(f"{name}: expected unique anchor {a!r}")
        data = data.replace(a,b)
    path.write_text(data,encoding="utf-8")


edit("vk_exec.c", [
    ("static const op_hdr *group_start(", """static void named_worker_report_at_frame(int recorded, uint64_t frame) {
    if (!vk_exec_named_worker_coverage_enabled || !recorded) return;
    static _Thread_local uint64_t last;
    const uint64_t window = frame / 60;
    if (window == last) return;
    last = window;
    named_worker_report();
}

static const op_hdr *group_start("""),
    ("    if (n) n_subs++;\n    if ((rt_trace & RT_TRACE_PERF) && n_subs >= 240) {\n"
     "        if (vk_exec_named_worker_coverage_enabled) named_worker_report();",
     "    if (n) n_subs++;\n    if (vk_exec_named_worker_coverage_enabled) named_worker_report_at_frame(n,\n"
     "        __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));\n"
     "    if ((rt_trace & RT_TRACE_PERF) && n_subs >= 240) {"),
])
edit("route_cadence.h", [
    ("    CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS",
     """    CAD_CAPTURE_NO_PROJECTION, CAD_CAPTURE_POOL_CHANGED, CAD_CAPTURE_TEXTURE_EPOCH,
    CAD_CAPTURE_SCENE, CAD_CAPTURE_ORDINAL, CAD_CAPTURE_AUTHORED_JOURNAL, CAD_CAPTURE_EPOCH_RACE,
    CAD_CAPTURE_EMPTY, CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS"""),
    ("void route_cadence_event(unsigned kind, uint64_t a, uint64_t b, uint64_t c);",
     """void route_cadence_event(unsigned kind, uint64_t a, uint64_t b, uint64_t c);
enum { CAD_WAIT_FENCE = 1, CAD_WAIT_EXEC, CAD_WAIT_PREFIX, CAD_WAIT_RESULT, CAD_WAIT_PRESENT };
extern int route_cadence_wait_on;
void route_cadence_wait_record(unsigned role, uint64_t began, uint64_t fence,
                               uint64_t point, uint64_t handed, uint64_t done);
void route_cadence_present_fence(uint64_t app, uint64_t finished, uint64_t fence, uint64_t preassigned);"""),
])
edit("route_cadence.inc", [
    ("sizeof(RouteCadenceApp) == 504", "sizeof(RouteCadenceApp) == 568"),
    ('{"NX2CAD4", route_cadence_apps,', '{"NX2CAD5", route_cadence_apps,'),
    ("    static unsigned count;\n    if (last != frame) last = frame, count = 0;\n    if (count >= 64) return;\n    ++count;",
     """    static unsigned count[2];
    if (last != frame) last = frame, count[0] = count[1] = 0;
    const unsigned is_cell = kind == CAD_TABLE_CELLS;
    if (count[is_cell] >= 16) return;
    ++count[is_cell];"""),
    ("    route_cadence_on = 1;", """    route_cadence_wait_path = cfg_get("NX2NAVI_ROUTE_CADENCE_WAITS");
    route_cadence_wait_on = route_cadence_wait_path && *route_cadence_wait_path;
    route_cadence_on = 1;"""),
    ("static void route_cadence_start(void) {", """enum { CAD_WAIT_CAPACITY = 8192 };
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

static void route_cadence_start(void) {"""),
    ("static void route_cadence_write(void) {", "static void route_cadence_write(void) {\n    route_cadence_wait_write();"),
])
edit("vk_backend.c", [
    ("        if (route_cadence_on) route_cadence_delivery(j.frame, delivered, shown, j.w, j.h, j.format);",
     "        if (route_cadence_on) route_cadence_delivery(j.frame, delivered, shown, j.w, j.h, j.format);\n"
     "        if (route_cadence_wait_on) route_cadence_present_fence(j.frame, delivered, f, j.value);"),
])
edit("vk_sync.c", [
    ("    int ok = fence_wait_impl(value, timeout_ns);\n    perf_end(PERF_FENCE, p0);",
     """    const uint64_t route_at = route_cadence_wait_on ? kern_now_ns() : 0;
    const uint64_t route_handed = route_at ? __atomic_load_n(&queued_v, __ATOMIC_ACQUIRE) : 0;
    const uint64_t route_done = route_at ? __atomic_load_n(&done, __ATOMIC_ACQUIRE) : 0;
    int ok = fence_wait_impl(value, timeout_ns);
    if (route_at) route_cadence_wait_record(CAD_WAIT_FENCE, route_at, value, 0, route_handed, route_done);
    perf_end(PERF_FENCE, p0);"""),
    ("    VkResult r = vkWaitSemaphores(c->device, &wi, timeout_ns);\n    if (r != VK_SUCCESS && r != VK_TIMEOUT) {",
     """    const uint64_t route_at = route_cadence_wait_on ? kern_now_ns() : 0;
    const uint64_t route_handed = route_at ? __atomic_load_n(&queued_v, __ATOMIC_ACQUIRE) : 0;
    const uint64_t route_done = route_at ? __atomic_load_n(&done, __ATOMIC_ACQUIRE) : 0;
    VkResult r = vkWaitSemaphores(c->device, &wi, timeout_ns);
    if (route_at) route_cadence_wait_record(CAD_WAIT_EXEC, route_at, value, 0, route_handed, route_done);
    if (r != VK_SUCCESS && r != VK_TIMEOUT) {"""),
    ("    if (r == VK_SUCCESS && wb_results) results_run(value);\n    perf_end(PERF_FENCE, p0);",
     """    if (r == VK_SUCCESS && wb_results) {
        const uint64_t result_at = route_at ? kern_now_ns() : 0;
        results_run(value);
        if (result_at) route_cadence_wait_record(CAD_WAIT_RESULT, result_at, value, 0, route_handed, route_done);
    }
    perf_end(PERF_FENCE, p0);"""),
    ("    do {\n        result = ROUTE_CALL(ROUTE_WAIT, vkWaitSemaphores(c->device, &wait, UINT64_C(20000000)));",
     """    const uint64_t route_at = route_cadence_wait_on ? kern_now_ns() : 0;
    const uint64_t route_handed = route_at ? __atomic_load_n(&queued_v, __ATOMIC_ACQUIRE) : 0;
    const uint64_t route_done = route_at ? __atomic_load_n(&done, __ATOMIC_ACQUIRE) : 0;
    do {
        result = ROUTE_CALL(ROUTE_WAIT, vkWaitSemaphores(c->device, &wait, UINT64_C(20000000)));"""),
    ("    } while (result == VK_TIMEOUT && !vk_device_is_lost());\n    if (result != VK_SUCCESS || vk_device_is_lost()) return 0;",
     """    } while (result == VK_TIMEOUT && !vk_device_is_lost());
    if (route_at) route_cadence_wait_record(CAD_WAIT_PREFIX, route_at, through.scene, point, route_handed, route_done);
    if (result != VK_SUCCESS || vk_device_is_lost()) return 0;"""),
])
edit("texture_table_draw.inc", [
    ("    if (prefix && (!named_table.installed ||\n        vk_texture_table_cut_pool(prefix) != vk_texture_table_cut_pool(named_table.cut))) return NULL;",
     """    if (prefix && (!named_table.installed ||
        vk_texture_table_cut_pool(prefix) != vk_texture_table_cut_pool(named_table.cut))) {
        if (route_cadence_on) route_cadence_add(named_table.installed ?
            CAD_CAPTURE_POOL_CHANGED : CAD_CAPTURE_NO_PROJECTION, 1);
        return NULL;
    }"""),
    ("        proof_mode = named_table_prefix_forward(at) ? proof_mode : 0;",
     """        if (proof_mode && !named_table_prefix_forward(at)) {
            if (route_cadence_on) {
                const unsigned cause = named_table.epoch != vk_texture_epoch() ? CAD_CAPTURE_TEXTURE_EPOCH :
                    at.scene != named_table.position.scene ? CAD_CAPTURE_SCENE : CAD_CAPTURE_ORDINAL;
                route_cadence_add(cause, 1);
            }
            proof_mode = 0;
        }"""),
    ("            if (!named_table_prefix_changes(prefix, dirty)) proof_mode = 0;",
     """            if (!named_table_prefix_changes(prefix, dirty)) {
                if (route_cadence_on) route_cadence_add(CAD_CAPTURE_AUTHORED_JOURNAL, 1);
                proof_mode = 0;
            }"""),
    ("                if (census) ++table_reuse_census.proof_epoch_retries;",
     "                if (census) ++table_reuse_census.proof_epoch_retries;\n"
     "                if (route_cadence_on) route_cadence_add(CAD_CAPTURE_EPOCH_RACE, 1);"),
    ("            if (base->ncells) return base;\n            named_table_base_release(base);",
     "            if (base->ncells) return base;\n"
     "            if (route_cadence_on) route_cadence_add(CAD_CAPTURE_EMPTY, 1);\n            named_table_base_release(base);"),
])
