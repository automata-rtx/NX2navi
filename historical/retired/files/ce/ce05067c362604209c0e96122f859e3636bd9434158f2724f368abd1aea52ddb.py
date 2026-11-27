"""Preserve telemetry while moving new-epoch invalidation onto exact watched pages."""
from pathlib import Path


RUNTIME=Path(__file__).resolve().parents[1]/"lane/runtime"
EPOCH=RUNTIME.parents[2]/"resource-core-hybrid-precise-epoch/lane/runtime"


def alter(file, pairs):
    p = RUNTIME/file
    s=p.read_text(encoding="utf-8")
    for a,b in pairs:
        if s.count(a)!=1:
            raise ValueError(f"{file}: unmatched epoch anchor {a!r}")
        s=s.replace(a,b)
    p.write_text(s,encoding="utf-8")


watch=(EPOCH/"texture_table_watch.h").read_text(encoding="utf-8")
part=watch[watch.index("uint64_t vk_mem_texture_dependency_snapshot_locked"):watch.index("static void texture_table_watch_regions")]
part=part.replace('rt_knob("TEXTURE_PRECISE_EPOCH", "0")','rt_knob("TEXTURE_PRECISE_EPOCH", "1")')
alter("texture_table_watch.h",[
    ("    uint64_t mapping, gpu_mapping, protection, bytes, images, content, schedule;",
     "    uint64_t mapping, gpu_mapping, protection, bytes, images, content, schedule, byte_serial;"),
    ("static void texture_table_watch_regions",part+"static void texture_table_watch_regions"),
    ("static void texture_table_watch_changes(TextureTableWatch *watch) {",
     "static void texture_table_watch_changes(TextureTableWatch *watch, uint32_t epoch, int new_epoch) {"),
    ("    complete &= vk_mem_dependency_events_locked(&watch->bytes, texture_table_watch_regions, watch);\n"
     "    texture_table_watch_census(watch, CAD_DIRTY_BYTES, &before);",
     "    if (texture_table_precise_epoch()) complete &= texture_table_epoch_refresh(watch, epoch, new_epoch);\n"
     "    else complete &= vk_mem_dependency_events_locked(&watch->bytes, texture_table_watch_regions, watch);\n"
     "    texture_table_watch_census(watch, texture_table_precise_epoch() && new_epoch ? CAD_DIRTY_SCENE : CAD_DIRTY_BYTES, &before);"),
])
alter("texture_table_draw.inc",[
    ("    texture_table_watch_changes(&named_table.watch);\n    if (named_table.epoch != vk_texture_epoch()) {\n"
     "        vk_mem_gen_lock_shared();\n        texture_table_watch_scene(&named_table.watch, vk_texture_epoch());",
     "    const uint32_t epoch = vk_texture_epoch();\n"
     "    texture_table_watch_changes(&named_table.watch, epoch, named_table.epoch != epoch);\n"
     "    if (!texture_table_precise_epoch() && named_table.epoch != epoch) {\n"
     "        vk_mem_gen_lock_shared();\n        texture_table_watch_scene(&named_table.watch, epoch);"),
])
