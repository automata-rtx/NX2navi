"""Create a source-pinned optional planner audit on the exact 12f runtime."""

from hashlib import sha256
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent


def one(body, old, new):
    if body.count(old) != 1:
        raise ValueError(f"Expected one diagnostic insertion: {old[:140]}")
    return body.replace(old, new, 1)


def draw(body):
    marker = "static void pool_flush(void) {\n    if (pool_nw) vkUpdateDescriptorSets(vk_ctx()->device, pool_nw, pool_w, 0, NULL);"
    body = one(body, marker, '''#include "texture_table_cost.inc"

static void pool_flush(void) {
    if (pool_nw) {
        uint64_t update = table_cost_clock();
        vkUpdateDescriptorSets(vk_ctx()->device, pool_nw, pool_w, 0, NULL);
        if (table_cost) {
            table_cost->writes_vk += pool_nw;
            table_cost->flushes++;
            table_cost_phase(update, &table_cost->vk_ns);
        }
    }''')
    marker = "    for (int i = 0; i < PL.nsets; i++) if (owners & (1u << i))\n        vk_texture_publication_commit_updates(PL.publication[i]);"
    body = one(body, marker, """    uint64_t seal = owners ? table_cost_clock() : 0;
""" + marker + """
    if (table_cost) table_cost_phase(seal, &table_cost->seal_ns);""")
    marker = "        vk_texture_publication_update_native(PL.publication[owner], entry, PL.image[entry], named_table_hold(entry));"
    body = one(body, marker, """        uint64_t publish = table_cost_clock();
""" + marker + """
        if (table_cost) {
            table_cost->writes++;
            table_cost_phase(publish, &table_cost->publish_ns);
        }""")
    marker = "static VkDescriptorSet pool_sync_draw(VkExec *ex, const VkPipeInfo *info) {\n    plat_mutex_lock(&named_table_planning);\n    TextureTableRefresh named = named_table_prepare(ex, info);"
    body = one(body, marker, """static VkDescriptorSet pool_sync_draw(VkExec *ex, const VkPipeInfo *info) {
    uint64_t cost_scope __attribute__((cleanup(table_cost_end))) = table_cost_begin();
    plat_mutex_lock(&named_table_planning);
    uint64_t planning = table_cost_clock();
    TextureTableRefresh named = named_table_prepare(ex, info);""")
    marker = "    plat_mutex_lock(&pool_mt);\n    named_marks_collect();\n    named_table_compare(&named);"
    body = one(body, marker, """    if (table_cost) {
        table_cost_phase(planning, &table_cost->plan_ns);
        table_cost->named += named.cut != NULL;
        table_cost->fallback += named.cut == NULL;
        table_cost->full += named.full;
        table_cost->retry += named.replay;
    }
    plat_mutex_lock(&pool_mt);
    uint64_t marks = table_cost_clock();
    named_marks_collect();
    if (table_cost) table_cost_phase(marks, &table_cost->marks_ns);
    uint64_t compare = table_cost_clock();
    named_table_compare(&named);
    if (table_cost) {
        table_cost_phase(compare, &table_cost->compare_ns);
        table_cost->changed += named.changed;
    }""")
    marker = "        if (named_images) named_table_install(ex, index, &named);\n        else {"
    body = one(body, marker, """        if (named_images) {
            uint64_t install = table_cost_clock();
            if (table_cost) table_cost->installed += named.count;
            named_table_install(ex, index, &named);
            if (table_cost) table_cost_phase(install, &table_cost->install_ns);
        } else {""")
    marker = "                if (!vk_sync_fence_wait(wait, UINT64_MAX))\n                    rt_fatal(\"vk: sampler descriptor retirement wait was not handed\");"
    body = one(body, marker, """                uint64_t waiting = table_cost_clock();
""" + marker + """
                if (table_cost) {
                    table_cost->waits++;
                    table_cost_phase(waiting, &table_cost->wait_ns);
                }""")
    marker = "        named_marks_prepare(index, named_images, (uint32_t)info->pool & ((1u << VK_POOL_KINDS) - 1u));"
    body = one(body, marker, """        marks = table_cost_clock();
""" + marker + """
        if (table_cost) table_cost_phase(marks, &table_cost->marks_ns);""")
    marker = "        uint64_t part = sampler_publication_bind(index, info, ex, named_images);"
    return one(body, marker, """        uint64_t bind = table_cost_clock();
""" + marker + """
        if (table_cost) table_cost_phase(bind, &table_cost->current_bind_ns);""")


def table(body):
    marker = "    (void)unused;\n    named_table.dirty[cell / 64] |= UINT64_C(1) << (cell % 64);"
    body = one(body, marker, """    (void)unused;
    const uint64_t bit = UINT64_C(1) << (cell % 64);
    if (table_cost) {
        table_cost->attempts[table_cost->cause]++;
        table_cost->dirty[table_cost->cause] += !(named_table.dirty[cell / 64] & bit);
    }
    named_table.dirty[cell / 64] |= bit;""")
    marker = "    for (uint32_t i = 0; !r->changed && i < r->count; i++) {\n        const TextureTableCell *cell = &r->cells[i];"
    body = one(body, marker, marker + "\n        if (table_cost) table_cost->compare_cells++;")
    marker = "    plat_mutex_lock(&pool_mt);\n    named_marks_collect();\n    if (PL.frame != r->frame)"
    body = one(body, marker, """    plat_mutex_lock(&pool_mt);
    uint64_t marks = table_cost_clock();
    named_marks_collect();
    if (table_cost) table_cost_phase(marks, &table_cost->marks_ns);
    if (PL.frame != r->frame)""")
    marker = "    int status = vk_texture_table_sample_locked(cut, cell->id, creation_budget, &sample);"
    body = one(body, marker, """    uint64_t sample_started = table_cost_clock();
""" + marker + """
    if (table_cost) {
        table_cost_phase(sample_started, &table_cost->sample_ns);
        table_cost->resolved++;
        table_cost->native += sample.sample.image != NULL;
        table_cost->missing += sample.sample.image == NULL;
        table_cost->current += sample.ordinary;
        RcRegistryPosition at = vk_exec_resource_position();
        table_cost->next_cut += sample.refresh_by.scene == at.scene && sample.refresh_by.ordinal == at.ordinal + 1;
    }""")
    marker = "            selected->view = get_view_actual(ex, sample.sample.image, &sample.sample.view, sample.sample.has_view,\n                type, 0, &selected->image, flat3d_pool_consuming);"
    body = one(body, marker, """            uint64_t choosing_view = table_cost_clock();
""" + marker + """
            if (table_cost) table_cost_phase(choosing_view, &table_cost->view_ns);""")
    marker = "                selected->hold = vk_texture_table_view_hold_locked(selected->image);"
    body = one(body, marker, """                uint64_t holding = table_cost_clock();
""" + marker + """
                if (table_cost) {
                    table_cost_phase(holding, &table_cost->hold_ns);
                    table_cost->held += selected->hold != NULL;
                }""")
    marker = "static int named_table_resolve_pending(VkExec *ex, TextureTableRefresh *r) {"
    body = one(body, marker, marker + "\n    uint64_t resolving = table_cost_clock();")
    marker = "        r->failed_cell = cell->id;\n        return 0;\n    }\n    return 1;"
    body = one(body, marker, """        r->failed_cell = cell->id;
        if (table_cost) table_cost_phase(resolving, &table_cost->resolve_ns);
        return 0;
    }
    if (table_cost) table_cost_phase(resolving, &table_cost->resolve_ns);
    return 1;""")
    marker = "    if (!r.full && r.cut != named_table.cut && !vk_texture_table_changes_locked(named_table.cut, r.cut, named_table_dirty, NULL))\n        r.full = 1;\n    if (r.full) vk_texture_table_members_locked(r.cut, named_table_dirty, NULL);\n    else named_table_schedule_pending(&r);"
    body = one(body, marker, """    table_cost_cause(COST_REGISTRATION);
    if (!r.full && r.cut != named_table.cut && !vk_texture_table_changes_locked(named_table.cut, r.cut, named_table_dirty, NULL))
        r.full = 1;
    table_cost_cause(r.full ? COST_FULL : COST_RETRY);
    if (r.full) vk_texture_table_members_locked(r.cut, named_table_dirty, NULL);
    else named_table_schedule_pending(&r);
    table_cost_cause(COST_POSITION);
    if (table_cost) table_cost->frontier += named_table.frontier.count;""")
    marker = "    texture_table_watch_changes(&named_table.watch);"
    body = one(body, marker, "    table_cost_cause(COST_WATCH);\n" + marker)
    marker = "    for (uint32_t node = fresh_deps_first(named_table.watch.ranges); node; node = fresh_deps_next(named_table.watch.ranges, node))\n        named_table_dirty((uint32_t)fresh_deps_owner(named_table.watch.ranges, node) - 1, NULL);"
    return one(body, marker, """    for (uint32_t node = fresh_deps_first(named_table.watch.ranges); node; node = fresh_deps_next(named_table.watch.ranges, node)) {
        if (table_cost) table_cost->watch_due++;
        named_table_dirty((uint32_t)fresh_deps_owner(named_table.watch.ranges, node) - 1, NULL);
    }
    table_cost_cause(COST_OTHER);""")


def main():
    proof = json.loads((ROOT / "verified-build.json").read_bytes())
    pins = json.loads((ROOT / "input-manifest.json").read_bytes())["effective_source_inputs"]
    output = HERE / "lane/runtime"
    output.mkdir(parents=True, exist_ok=True)
    files = {"runtime/texture_table_cost.inc": (HERE / "texture_table_cost.inc").read_bytes()}
    changes = {"runtime/vk_exec_draw.c": draw, "runtime/texture_table_draw.inc": table}
    for name, transform in changes.items():
        path = ROOT / "inputs" / name
        original = path.read_bytes()
        if sha256(original).hexdigest() != pins[name]:
            raise ValueError(f"The observed source changed: {name}")
        files[name] = transform(path.read_text(encoding="utf-8")).encode("utf-8")
    for name, data in files.items():
        (HERE / "lane" / name).write_bytes(data)
    manifest = {"parent_exe_sha256": proof["sha256"], "layout_changes": False,
                "files": {name: {"sha256": sha256(data).hexdigest()} for name, data in files.items()}}
    (HERE / "lane/composition-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")


if __name__ == "__main__":
    main()
