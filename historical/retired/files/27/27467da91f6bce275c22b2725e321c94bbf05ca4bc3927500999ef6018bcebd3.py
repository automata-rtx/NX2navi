"""Build clean cadence and replay sampling hooks on the verified renderer."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT.parent
CAD = BUILD / "resource-core-hybrid-player-cadence/lane/runtime"
BASE = BUILD / "resource-core-hybrid-player-replay-costs"
OUT = ROOT / "lane/runtime"


def one(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"unexpected source anchor {old!r}")
    return text.replace(old, new)


def put(name, text):
    (OUT / name).write_text(text, encoding="utf-8", newline="\n")


def read(name):
    return (CAD / name).read_text()


def main():
    h = read("route_cadence.h")
    h = one(h, '    CAD_COUNTERS', '''    CAD_NAMED_PLAN_NS, CAD_NAMED_INSTALL_NS, CAD_DRAW_PREP_NS, CAD_DECLARE_NS,
    CAD_NAMED_PLAN_CALLS, CAD_NAMED_INSTALL_CALLS, CAD_DRAW_PREP_CALLS, CAD_DECLARE_CALLS,
    CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS''')
    h = one(h, "#include <stdint.h>", '#include <stdint.h>\n#include "host.h"')
    h = one(h, "\n#endif", '''
typedef struct CadenceScope {
    struct CadenceScope *parent;
    uint64_t started, children;
    unsigned kind;
} CadenceScope;
void route_cadence_scope_begin(CadenceScope *scope, unsigned kind);
void route_cadence_scope_end(CadenceScope *scope);
void route_cadence_scene(uint32_t width, uint32_t height);

#define CADENCE_SCOPE(name, kind) \\
    CadenceScope name __attribute__((cleanup(route_cadence_scope_end))) = {0}; \\
    if (route_cadence_on) route_cadence_scope_begin(&name, kind)

#endif''')
    put("route_cadence.h", h)

    c = read("route_cadence.inc")
    c = one(c, 'sizeof(RouteCadenceApp) == 96', 'sizeof(RouteCadenceApp) == 176')
    c = one(c, '    route_cadence_on = 1;', '''    uint64_t min = UINT64_MAX;
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t start = kern_now_ns();
        uint64_t elapsed = kern_now_ns() - start;
        if (elapsed && elapsed < min) min = elapsed;
    }
    rt_log("route cadence: adjacent clock read minimum positive ns=%llu",
           (unsigned long long)(min == UINT64_MAX ? 0 : min));
    route_cadence_on = 1;''')
    c = one(c, 'static void route_cadence_present', '''static _Thread_local CadenceScope *cadence_scope;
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
    if (size > cadence_scene_extent) cadence_scene_extent = size;
}

static void route_cadence_present''')
    c = one(c, '    const int64_t world = frame_step_world_us();', '''    const int64_t world = frame_step_world_us();
    const uint64_t scene = cadence_scene_extent;
    cadence_scene_extent = 0;''')
    c = one(c, '    for (unsigned i = 0; i < CAD_COUNTERS; i++) row->work[i] = __atomic_exchange_n(&route_cadence_work[i], 0, __ATOMIC_RELAXED);',
            '''    for (unsigned i = 0; i < CAD_SCENE_WIDTH; i++) row->work[i] = __atomic_exchange_n(&route_cadence_work[i], 0, __ATOMIC_RELAXED);
    row->work[CAD_SCENE_WIDTH] = scene >> 32;
    row->work[CAD_SCENE_HEIGHT] = (uint32_t)scene;''')
    c = one(c, '{"NX2CAD1",', '{"NX2CAD2",')
    put("route_cadence.inc", c)

    p = read("perf.c")
    p = one(p, '    if (!(rt_trace & RT_TRACE_PERF)) return;\n    plat_mutex_lock(&seg_lock);',
            '    if (!(rt_trace & RT_TRACE_PERF) && !route_cadence_on) return;\n    plat_mutex_lock(&seg_lock);')
    p = one(p, '    if (route_cadence_on) route_cadence_present(frame, now);',
            '''    if (route_cadence_on) {
        route_cadence_present(frame, now);
        if (!(rt_trace & RT_TRACE_PERF)) {
            char marker[sizeof seg_next] = "";
            plat_mutex_lock(&seg_lock);
            if (seg_asked) memcpy(marker, seg_next, sizeof marker), seg_asked = 0;
            plat_mutex_unlock(&seg_lock);
            if (*marker) rt_log("route cadence marker: %s frame=%llu", marker, (unsigned long long)frame);
        }
    }''')
    put("perf.c", p)

    d = read("texture_table_draw.inc")
    d = one(d, '    ROUTE_STAGE(route_plan, ROUTE_NAMED_PLAN);',
            '    CADENCE_SCOPE(cadence_plan, CAD_NAMED_PLAN_NS);\n    ROUTE_STAGE(route_plan, ROUTE_NAMED_PLAN);')
    d = one(d, '    ROUTE_STAGE(route_install, ROUTE_NAMED_INSTALL);',
            '    CADENCE_SCOPE(cadence_install, CAD_NAMED_INSTALL_NS);\n    ROUTE_STAGE(route_install, ROUTE_NAMED_INSTALL);')
    put("texture_table_draw.inc", d)

    d = read("vk_exec_draw.c")
    d = one(d, 'static int prepare_draw_ex(VkExec *ex, int prim, int32_t count, int restart, int mesh, int direct_mesh) {',
            'static int prepare_draw_ex(VkExec *ex, int prim, int32_t count, int restart, int mesh, int direct_mesh) {\n    CADENCE_SCOPE(cadence_draw, CAD_DRAW_PREP_NS);')
    put("vk_exec_draw.c", d)

    d = read("vk_exec.c")
    d = one(d, 'static void *resource_declare(VkExec *ex, const op_hdr *op, uint32_t count, int state_only) {',
            'static void *resource_declare(VkExec *ex, const op_hdr *op, uint32_t count, int state_only) {\n    CADENCE_SCOPE(cadence_declare, CAD_DECLARE_NS);')
    put("vk_exec.c", d)
    put("vk_backend.c", read("vk_backend.c"))

    d = (BASE / "baseline-e3e65652/runtime/vk_dlaa.c").read_text()
    d = '#include "route_cadence.h"\n' + d
    d = one(d, 'void vk_dlaa_pass(VkExec *ex) {\n    const VkExecTarget *c = &ex->color[0], *z = &ex->depth;\n    if (!dl_active()) return;',
            '''void vk_dlaa_pass(VkExec *ex) {
    const VkExecTarget *c = &ex->color[0], *z = &ex->depth;
    if (route_cadence_on && ex->pass_ncolor >= 3 && z->image && z->format == VK_FORMAT_D32_SFLOAT &&
            z->width >= DLAA_SCENE_MIN_W && c->image && c->format == VK_FORMAT_R8G8B8A8_UNORM &&
            c->width == z->width && c->height == z->height && c->samples <= 1 && !c->is3d)
        route_cadence_scene(z->width, z->height);
    if (!dl_active()) return;''')
    put("vk_dlaa.c", d)

    d = (BASE / "baseline-e3e65652/runtime/prof_win.c").read_text()
    d = one(d, 'static uint64_t total, dropped;', '''static uint64_t total, dropped;
#define RAW_SAMPLE_CAPACITY 65536
typedef struct {
    uint64_t timestamp, suspend_ns;
    DWORD tid;
    uint32_t depth;
    uint64_t chain[PROF_DEPTH];
} RawSample;
static RawSample *raw_samples;
static uint32_t raw_count, raw_overflow;

static void record_raw(uint64_t timestamp, uint64_t stopped, DWORD tid, const uint64_t *chain, uint32_t depth) {
    if (raw_count == RAW_SAMPLE_CAPACITY) { raw_overflow++; return; }
    RawSample *row = &raw_samples[raw_count++];
    row->timestamp = timestamp;
    row->suspend_ns = stopped;
    row->tid = tid;
    row->depth = depth;
    if (depth) memcpy(row->chain, chain, depth * sizeof *chain);
}''')
    d = one(d, '    for (unsigned tick = 0; !stop; tick++) {',
            '    uint32_t delay_seed = 0x51e8a6dfu;\n    for (unsigned tick = 0; !stop; tick++) {')
    d = one(d, '            LARGE_INTEGER due = {.QuadPart = -10000};   // 1 ms',
            '''            delay_seed = delay_seed * 1664525u + 1013904223u;
            const long wait_us = raw_samples ? 2000 + (long)((delay_seed >> 16) % 2001) : 1000;
            LARGE_INTEGER due = {.QuadPart = -10 * (LONGLONG)wait_us};''')
    d = one(d, '            Sleep(1);', '            Sleep(raw_samples ? 3 : 1);')
    d = one(d, '        uint64_t now = slow_ns ? kern_now_ns() : 0;',
            '        uint64_t now = slow_ns || raw_samples ? kern_now_ns() : 0;\n        int attempted = 0;')
    d = one(d, '            uint64_t stop0 = slow_ns ? kern_now_ns() : 0;',
            '''            attempted = 1;
            uint64_t stop0 = slow_ns || raw_samples ? kern_now_ns() : 0;''')
    d = one(d, '            if (SuspendThread(t->h) == (DWORD)-1) continue;',
            '''            if (SuspendThread(t->h) == (DWORD)-1) {
                if (raw_samples) record_raw(stop0, 0, t->tid, NULL, 0);
                continue;
            }''')
    d = one(d, '''            ResumeThread(t->h);
            if (!ok) continue;
            count_rip(ctx.Rip);
            uint64_t chain[PROF_DEPTH] = {ctx.Rip};
            uint32_t d = n ? unwind_copy(&ctx, ctx.Rsp, n, chain) : 0;''',
            '''            ResumeThread(t->h);
            if (raw_samples) {
                const uint64_t stopped = kern_now_ns() - stop0;
                uint64_t chain[PROF_DEPTH] = {ok ? ctx.Rip : 0};
                uint32_t depth = ok ? (n ? unwind_copy(&ctx, ctx.Rsp, n, chain) : 0) : 0;
                record_raw(stop0, stopped, t->tid, chain, ok ? (depth ? depth : 1) : 0);
                continue;
            }
            if (!ok) continue;
            count_rip(ctx.Rip);
            uint64_t chain[PROF_DEPTH] = {ctx.Rip};
            uint32_t d = n ? unwind_copy(&ctx, ctx.Rsp, n, chain) : 0;''')
    d = one(d, '            if (ctx.Rip >= exe_lo && ctx.Rip < exe_hi) t->in_exe++;\n        }',
            '''            if (ctx.Rip >= exe_lo && ctx.Rip < exe_hi) t->in_exe++;
        }
        if (raw_samples && !attempted) record_raw(now, 0, 0, NULL, 0);''')
    d = one(d, '    write_modules(f);\n    int cnt = 0;', '''    write_modules(f);
    if (raw_samples) {
        fprintf(f, "raw-samples %u overflow %u\\n", raw_count, raw_overflow);
        for (uint32_t i = 0; i < raw_count; ++i) {
            const RawSample *row = &raw_samples[i];
            fprintf(f, "point %llu %llu %lu", (unsigned long long)row->timestamp,
                    (unsigned long long)row->suspend_ns, row->tid);
            for (uint32_t k = 0; k < row->depth; ++k) fprintf(f, " %llx", (unsigned long long)row->chain[k]);
            fputc('\\n', f);
        }
        fclose(f);
        return;
    }
    int cnt = 0;''')
    d = one(d, '    walk_mods_init();',
            '''    if (only_replay && cfg_get("NX2NAVI_PROFILE_RAW")) {
        raw_samples = calloc(RAW_SAMPLE_CAPACITY, sizeof *raw_samples);
        if (!raw_samples) rt_fatal("prof: cannot allocate raw replay samples");
        chains = 1;
    }
    walk_mods_init();''')
    put("prof_win.c", d)


if __name__ == "__main__":
    main()
