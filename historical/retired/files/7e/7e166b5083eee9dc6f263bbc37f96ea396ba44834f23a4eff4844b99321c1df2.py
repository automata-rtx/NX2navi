"""Count real alternate reach and keep the guarded direct fallback visible."""
from pathlib import Path

HERE=Path(__file__).resolve().parent
RUNTIME=HERE.parent/"lane/runtime"
COUNTERS=("indirect_subject","indirect_eligible","indirect_ready","indirect_admitted",
          "indirect_fallback","indirect_prefix_or_unready","indirect_driver_writes")


def edit(name, replacements):
    f=RUNTIME/name
    s=f.read_text(encoding="utf-8")
    for before,after in replacements:
        if s.count(before)!=1:
            raise ValueError(f"{name}: anchor {before!r} does not match")
        s=s.replace(before,after)
    f.write_text(s,encoding="utf-8")


edit("route_cadence.h", [
    ("    CAD_CAPTURE_EMPTY, CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS",
     "    CAD_CAPTURE_EMPTY,\n" +
     "".join(f"    CAD_{key.upper()},\n" for key in COUNTERS) +
     "    CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS"),
])
edit("route_cadence.inc", [
    ("sizeof(RouteCadenceApp) == 568",f"sizeof(RouteCadenceApp) == {568+8*len(COUNTERS)}"),
])
edit("texture_indirect_arena.inc", [
    ('rt_knob("TEXTURE_INDIRECT", "0")', 'rt_knob("TEXTURE_INDIRECT", "1")'),
])
edit("vk_exec_draw.c", [
    ("    if (indirect && !continued && (indirect->pool & VK_PIPE_POOL_INDIRECT)) {", """    if (route_cadence_on && indirect && (continued || !(indirect->pool & VK_PIPE_POOL_INDIRECT)))
        route_cadence_add(CAD_INDIRECT_PREFIX_OR_UNREADY, 1);
    if (indirect && !continued && (indirect->pool & VK_PIPE_POOL_INDIRECT)) {
        const uint64_t indirect_writes = route_cadence_on ? indirect_pool.writes : 0;"""),
    ("            indirect_bind(ex, indirect, root);", """            indirect_bind(ex, indirect, root);
            if (route_cadence_on) {
                route_cadence_add(CAD_INDIRECT_ADMITTED, 1);
                route_cadence_add(CAD_INDIRECT_DRIVER_WRITES, indirect_pool.writes - indirect_writes);
            }"""),
    ("        indirect_pool.refused++;", """        indirect_pool.refused++;
        if (route_cadence_on) {
            route_cadence_add(CAD_INDIRECT_FALLBACK, 1);
            route_cadence_add(CAD_INDIRECT_DRIVER_WRITES, indirect_pool.writes - indirect_writes);
        }"""),
    ("        if (image_kinds && !(image_kinds & ~INDIRECT_IMAGE_KINDS) && indirect_option() &&",
     """        if (route_cadence_on && image_kinds) route_cadence_add(CAD_INDIRECT_SUBJECT, 1);
        if (image_kinds && !(image_kinds & ~INDIRECT_IMAGE_KINDS) && indirect_option() &&"""),
    ("            vk_exec_resource_position().scene && nvn_texture_pool_publication_identity(ex->tex_pool).incarnation)\n"
     "            cx->indirect_pipeline = vk_pipeline_graphics_indirect_acquire(&s, &cx->indirect_pipe_info, &indirect_use);",
     """            vk_exec_resource_position().scene && nvn_texture_pool_publication_identity(ex->tex_pool).incarnation) {
            if (route_cadence_on) route_cadence_add(CAD_INDIRECT_ELIGIBLE, 1);
            cx->indirect_pipeline = vk_pipeline_graphics_indirect_acquire(&s, &cx->indirect_pipe_info, &indirect_use);
            if (route_cadence_on && cx->indirect_pipe_info) route_cadence_add(CAD_INDIRECT_READY, 1);
        }"""),
])
