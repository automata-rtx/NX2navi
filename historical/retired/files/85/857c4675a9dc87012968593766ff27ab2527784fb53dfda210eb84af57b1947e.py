"""Compose the exact 3ed accepted runtime, precise dependency watcher and route observations."""
from hashlib import sha256
import json
from pathlib import Path


OUT = Path(__file__).resolve().parents[1]
BUILD = OUT.parent
PARENT = BUILD / "resource-core-hybrid-player-clean-delta"
BASE = PARENT / "inputs/runtime"
WATCH = BUILD / "resource-core-hybrid-player-exact-texture-deps/lane/runtime"
COVERAGE = BUILD / "resource-core-hybrid-named-worker-coverage/lane/runtime"
REUPLOAD = BUILD / "resource-core-hybrid-reupload-proof/lane/runtime"
LANE = OUT / "lane/runtime"
LANE.mkdir(parents=True, exist_ok=True)


def edit(name, replacements, origin=None):
    source = (origin or BASE) / name
    text = source.read_text(encoding="utf-8")
    for old, new in replacements:
        if text.count(old) != 1:
            raise ValueError(f"{name}: {text.count(old)} occurrences of {old!r}")
        text = text.replace(old, new)
    (LANE / name).write_text(text, encoding="utf-8")


receipt = json.loads((PARENT / "verified-build.json").read_bytes())
parent_sha = "3ed426a666b341373cdf36f717946c5d89a7202e587b97a8c7a37d00c68c7275"
assert sha256((PARENT / "ocarina.exe").read_bytes()).hexdigest() == receipt["sha256"] == parent_sha

extras = [
    "DIRTY_CPU_MAP", "DIRTY_GPU_MAP", "DIRTY_PROTECTION", "DIRTY_BYTES", "DIRTY_ADDRESS",
    "DIRTY_CONTENT", "DIRTY_SCHEDULE", "DIRTY_FALLBACK", "DIRTY_SCENE", "DIRTY_WATCH_ROWS",
    "DIRTY_FRONTIER_ROWS", "DIRTY_RETRY_ROWS", "DIRTY_AUTHORED_ROWS",
    "PREFIX_NO_BASE", "PREFIX_MODE", "PREFIX_EPOCH", "PREFIX_KINDS", "PREFIX_ORDER",
    "PREFIX_VOLUME", "PREFIX_WRITES", "PREFIX_JOURNAL", "PREFIX_PROOF_EPOCH", "PREFIX_LIVE_JOURNAL",
    "PREFIX_CENSUS", "PREFIX_DISABLED",
    "PHYSICAL_WRITES", "CUT_ROTATIONS", "CUT_WITHOUT_WRITES",
    "GPU_SAMPLED_PARTS", "GPU_MISSED_PARTS", "GPU_SAMPLED_MIRROR_NS",
    "MIRROR_TO_BYTES", "MIRROR_FROM_BYTES", "TEXTURE_UP_SOURCE_BYTES", "TEXTURE_UPLOAD_CALLS",
    "SCENE_MATCHES",
]
scope_marker = "    CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS"
edit("route_cadence.h", [
    (scope_marker, "".join(f"    CAD_{name},\n" for name in extras) + scope_marker),
    ("extern int route_cadence_on;", "extern int route_cadence_on, route_cadence_gpu, route_cadence_work_capture;\n"
     "void route_cadence_event(unsigned kind, uint64_t a, uint64_t b, uint64_t c);"),
    ("int shown, uint32_t width, uint32_t height);", "int shown, uint32_t width, uint32_t height, uint32_t source_format);"),
])
edit("route_cadence.inc", [
    ("sizeof(RouteCadenceApp) == 216", f"sizeof(RouteCadenceApp) == {216+8*len(extras)}"),
    ("int route_cadence_on;", """int route_cadence_on, route_cadence_gpu, route_cadence_work_capture;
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
}"""),
    ("    route_cadence_on = 1;", """    route_cadence_gpu = cfg_bool("NX2NAVI_ROUTE_CADENCE_GPU");
    route_cadence_work_capture = cfg_bool("NX2NAVI_ROUTE_CADENCE_WORK");
    route_cadence_on = 1;"""),
    ("    if (size > cadence_scene_extent)", "    route_cadence_add(CAD_SCENE_MATCHES, 1);\n    if (size > cadence_scene_extent)"),
    ("int shown, uint32_t width, uint32_t height) {","int shown, uint32_t width, uint32_t height, uint32_t source_format) {"),
    ("shown != 0, width, height, 0};", "shown != 0, width, height, source_format};"),
    ('{"NX2CAD3", route_cadence_apps,', '{"NX2CAD4", route_cadence_apps,'),
    ("__atomic_load_n(&route_cadence_overflow, __ATOMIC_RELAXED), 0};",
     "__atomic_load_n(&route_cadence_overflow, __ATOMIC_RELAXED), route_cadence_events};"),
    ("fwrite(route_cadence_delivery_rows, sizeof *route_cadence_delivery_rows, header.deliveries, out) == header.deliveries;",
     "fwrite(route_cadence_delivery_rows, sizeof *route_cadence_delivery_rows, header.deliveries, out) == header.deliveries &&\n"
     "        fwrite(route_cadence_event_rows, sizeof *route_cadence_event_rows, header.reserved, out) == header.reserved;"),
])
edit("vk_backend.c", [
    ("route_cadence_delivery(j.frame, delivered, shown, j.w, j.h);",
     "route_cadence_delivery(j.frame, delivered, shown, j.w, j.h, j.format);"),
])
edit("vk_dlaa.c", [
    ("route_cadence_on && ex->pass_ncolor >= 3 && z->image", "route_cadence_on && ex->pass_ncolor && z->image"),
    ("z->width >= DLAA_SCENE_MIN_W && c->image && c->format == VK_FORMAT_R8G8B8A8_UNORM &&",
     "c->image && c->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 &&"),
])
edit("fresh_deps.c", [
    ("    unsigned shift;", "    unsigned shift;\n    uint32_t dirty_count;"),
    ("    d->last = id;", "    d->last = id;\n    ++d->dirty_count;"),
    ("    n->dirty = 0, n->prev = n->next = 0;", "    n->dirty = 0, n->prev = n->next = 0;\n    --d->dirty_count;"),
    ("void fresh_deps_clean(FreshDeps *d, uint32_t id) {",
     "uint32_t fresh_deps_dirty_count(const FreshDeps *d) { return d->dirty_count; }\n\n"
     "void fresh_deps_clean(FreshDeps *d, uint32_t id) {"),
], WATCH)
edit("fresh_deps.h", [
    ("void fresh_deps_mark(FreshDeps *d, uint32_t node);",
     "uint32_t fresh_deps_dirty_count(const FreshDeps *d);\nvoid fresh_deps_mark(FreshDeps *d, uint32_t node);"),
], WATCH)
watch_lines = [
    ("int complete = ", "mem_mapping_events(&watch->mapping, texture_table_watch_regions, watch);", "CPU_MAP"),
    ("complete &= ", "vk_texture_table_gpu_mapping_events(&watch->gpu_mapping, texture_table_watch_regions, watch);", "GPU_MAP"),
    ("complete &= ", "mem_protection_events(&watch->protection, texture_table_watch_regions, watch);", "PROTECTION"),
    ("complete &= ", "vk_mem_dependency_events_locked(&watch->bytes, texture_table_watch_regions, watch);", "BYTES"),
    ("complete &= ", "vk_texture_table_source_changes_locked(&watch->images, texture_table_watch_address, watch);", "ADDRESS"),
]
edit("texture_table_watch.h", [
    ('#include "fresh_deps.h"', '#include "fresh_deps.h"\n#include "route_cadence.h"'),
    ("    uint64_t mapping, gpu_mapping, protection, bytes, images, content, schedule;",
     "    uint64_t mapping, gpu_mapping, protection, bytes, images, content, schedule;\n    unsigned observation;\n    int capture;"),
    ("    TextureTableWatch *watch = opaque;\n    if (first", "    TextureTableWatch *watch = opaque;\n"
     "    if (watch->capture) route_cadence_event(watch->observation, first, last, 0);\n    if (first"),
    ("    fresh_deps_mark_start(watch->ranges, address);",
     "    if (watch->capture) route_cadence_event(watch->observation, address, 0, 0);\n"
     "    fresh_deps_mark_start(watch->ranges, address);"),
    ("    if (range.backing != 1) return;",
     "    if (watch->capture) route_cadence_event(watch->observation, range.offset, range.size, range.backing);\n"
     "    if (range.backing != 1) return;"),
    ("static void texture_table_watch_changes(TextureTableWatch *watch) {",
     """// Each source gets newly queued dependency nodes. The renderer independently counts unique dirty rows.
static void texture_table_watch_census(TextureTableWatch *watch, unsigned source, uint32_t *before) {
    if (!route_cadence_on) return;
    const uint32_t now = fresh_deps_dirty_count(watch->ranges);
    if (now != *before) route_cadence_add(source, now - *before);
    *before = now;
}

static void texture_table_watch_changes(TextureTableWatch *watch) {
    uint32_t before = route_cadence_on ? fresh_deps_dirty_count(watch->ranges) : 0;
    watch->capture = route_cadence_work_capture &&
        __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) % 32 == 13;"""),
    *[("    " + prefix + expr, f"    if (watch->capture) watch->observation = CAD_DIRTY_{label};\n"
       f"    {prefix}{expr}\n    texture_table_watch_census(watch, CAD_DIRTY_{label}, &before);")
      for prefix, expr, label in watch_lines],
    ("    while (complete && watch->content < content_end)", "    if (watch->capture) watch->observation = CAD_DIRTY_CONTENT;\n"
     "    while (complete && watch->content < content_end)"),
    ("    while (complete && watch->schedule < schedule_end)",
     "    texture_table_watch_census(watch, CAD_DIRTY_CONTENT, &before);\n"
     "    if (watch->capture) watch->observation = CAD_DIRTY_SCHEDULE;\n"
     "    while (complete && watch->schedule < schedule_end)"),
    ("    // Both event histories", "    texture_table_watch_census(watch, CAD_DIRTY_SCHEDULE, &before);\n"
     "    // Both event histories"),
    ("        watch->schedule = schedule_end;\n        fresh_deps_mark_all(watch->ranges);",
     "        watch->schedule = schedule_end;\n        fresh_deps_mark_all(watch->ranges);\n"
     "        texture_table_watch_census(watch, CAD_DIRTY_FALLBACK, &before);"),
    ("    const uint32_t *regions = fresh_deps_regions(watch->ranges, &count);",
     "    uint32_t before = route_cadence_on ? fresh_deps_dirty_count(watch->ranges) : 0;\n"
     "    const uint32_t *regions = fresh_deps_regions(watch->ranges, &count);"),
    ("        fresh_deps_observe(watch->ranges, region, observed, tracked);\n    }",
     "        fresh_deps_observe(watch->ranges, region, observed, tracked);\n    }\n"
     "    texture_table_watch_census(watch, CAD_DIRTY_SCENE, &before);"),
], WATCH)
edit("vk_texture.c", [
    ('#include "vk.h"', '#include "vk.h"\n#include "route_cadence.h"'),
    ("    vk_texstat_add(VK_TS_UPLOAD, 0, src_bytes);",
     "    vk_texstat_add(VK_TS_UPLOAD, 0, src_bytes);\n"
     "    if (route_cadence_on) {\n        route_cadence_add(CAD_TEXTURE_UP_SOURCE_BYTES, src_bytes);\n"
     "        route_cadence_add(CAD_TEXTURE_UPLOAD_CALLS, 1);\n    }"),
    ("    static uint64_t dep_log_at;", """    static uint64_t reupload_log_at;
    if (reupload_proof.captures && f != reupload_log_at) {
        reupload_log_at = f;
        cpu_sample_reupload_report(f * 60);
    }
    static uint64_t dep_log_at;"""),
], WATCH)
edit("vk_cpu_sample_source.inc", [], REUPLOAD)
edit("vk_exec.h", [], COVERAGE)
edit("vk_exec.c", [
    ("    const int coverage = vk_exec_named_worker_coverage_enabled;",
     "    const int coverage = vk_exec_named_worker_coverage_enabled &&\n"
     "        __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) % 4 == 1;"),
], COVERAGE)
edit("vk_memory.c", [
    ('#include "vk.h"', '#include "vk.h"\n#include "route_cadence.h"'),
    ("    qsort(a, (size_t)n, sizeof *a, range_cmp);", "    const uint64_t start_bytes = *bytes;\n"
     "    qsort(a, (size_t)n, sizeof *a, range_cmp);"),
    ("        *copies += (uint64_t)k;\n    }\n    return rec;", "        *copies += (uint64_t)k;\n    }\n"
     "    if (route_cadence_on && *bytes != start_bytes)\n"
     "        route_cadence_add(to_mirror ? CAD_MIRROR_TO_BYTES : CAD_MIRROR_FROM_BYTES, *bytes - start_bytes);\n"
     "    return rec;"),
])
edit("vk_sync.c", [
    ('#include "vk.h"', '#include "vk.h"\n#include "route_cadence.h"'),
    ("    if (ts_state != 1 || !perf_gpu_timing()) {\n        if (ts_state || !perf_gpu_timing()) return -1;",
     """    const int enabled = perf_gpu_timing() || (route_cadence_gpu &&
        __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) % 8 == 3);
    if (ts_state != 1 || !enabled) {
        if (ts_state || !enabled) return -1;"""),
    ("    VkCtx *c = vk_ctx();\n    uint64_t v[2];",
     "    VkCtx *c = vk_ctx();\n    int read = 0;\n    uint64_t v[2];"),
    ("                perf_gpu_busy((uint64_t)ns);",
     "                perf_gpu_busy((uint64_t)ns);\n"
     "                if (route_cadence_gpu && t->mirror) route_cadence_add(CAD_GPU_SAMPLED_MIRROR_NS, ns);"),
    ("            plat_inc64(&ts_parts);\n        } else",
     "            read = 1;\n            plat_inc64(&ts_parts);\n        } else"),
    ("    __atomic_store_n(&ts_busy[t->pair], 0, __ATOMIC_RELEASE);",
     "    if (route_cadence_gpu) route_cadence_add(read ? CAD_GPU_SAMPLED_PARTS : CAD_GPU_MISSED_PARTS, 1);\n"
     "    __atomic_store_n(&ts_busy[t->pair], 0, __ATOMIC_RELEASE);"),
])

exec(compile((OUT / "offline/append_table.py").read_text(encoding="utf-8-sig"), "append_table.py", "exec"))

recipe = (PARENT / "build_candidate.py").read_text(encoding="utf-8")
recipe = recipe.replace("BASELINE = OUT / 'baseline-9e89bbd5'", f"""PUBLISHED_PARENT = OUT.parent / '{PARENT.name}'
PUBLISHED_SHA = {parent_sha!r}
PUBLISHED_INPUT = {receipt["input_manifest_sha256"]!r}
PUBLISHED_ARCHIVE = {receipt["archive_sha256"]!r}
BASELINE = OUT / 'baseline-3ed426a6'""")
recipe = recipe.replace("    control = previous[\"baseline_link_control\"]",
    """    previous, ordered, linked = verify_previous(hybrid, linked, ordered, PUBLISHED_PARENT, PUBLISHED_SHA,
        PUBLISHED_INPUT, PUBLISHED_ARCHIVE, CAPTURE_SHA)
    control = previous["baseline_link_control"]""")

start, end = recipe.index("NATIVE_UNITS = "), recipe.index("OPTIONAL_UNITS")
recipe = recipe[:start] + "NATIVE_UNITS = {'vk_exec_draw.c', 'vk_exec.c', 'vk_backend.c', 'perf.c', 'vk_dlaa.c', 'vk_memory.c', 'vk_texture.c', 'fresh_deps.c', 'vk_sync.c'}\n" + recipe[end:]
recipe = recipe.replace("NATIVE_PRIVATE = {", "NATIVE_PRIVATE = {\n    'runtime/route_cadence.h', 'runtime/route_cadence.inc', 'runtime/fresh_deps.h', 'runtime/texture_table_watch.h', 'runtime/vk_exec.h', 'runtime/vk_cpu_sample_source.inc',")
recipe = recipe.replace('"vk_gpa.c", "vk_tonemap.c", "perf.c"}', '"vk_gpa.c", "vk_tonemap.c", "perf.c", "prof_win.c"}')
recipe = recipe.replace('ZipFile(CAPTURE_PARENT / "source-overlay.zip")','ZipFile(PUBLISHED_PARENT / "source-overlay.zip")')
recipe = recipe.replace('"parent_input_manifest_sha256": CAPTURE_INPUT','"parent_input_manifest_sha256": PUBLISHED_INPUT')
recipe = recipe.replace('check_runnable(CAPTURE_PARENT, CAPTURE_SHA)', 'check_runnable(PUBLISHED_PARENT, PUBLISHED_SHA)')
recipe = recipe.replace('{"parent": CAPTURE_SHA, "lane": lane,', '{"parent": PUBLISHED_SHA, "lane": lane,')
recipe = recipe.replace('{"exe_sha256": CAPTURE_SHA, "inputs": expected}', '{"exe_sha256": PUBLISHED_SHA, "inputs": expected}')
recipe = recipe.replace('CAPTURE_SHA[:8]} with', 'PUBLISHED_SHA[:8]} with')
recipe = recipe.replace('"parent_exe_sha256": CAPTURE_SHA', '"parent_exe_sha256": PUBLISHED_SHA')
(OUT / "build_candidate.py").write_text(recipe, encoding="utf-8")
(OUT / "offline/schema.json").write_text(json.dumps([name.lower() for name in extras], indent=2)+"\n",encoding="utf-8")

files = [path.relative_to(OUT / "lane").as_posix() for path in sorted(LANE.glob("*")) if path.is_file()]
(OUT / "lane.json").write_text(json.dumps({"layout_changes": False, "files": files}, indent=2)+"\n", encoding="utf-8")