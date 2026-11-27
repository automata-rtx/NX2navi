"""Add save-free authored texture-table controls to the one shared native driver."""

from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
WORKTREE = HERE.parents[2]


def augment(out, original, source, one, overrides, *, replay=True, standalone=None):
    marker = '#include "focused_sampler_probe.inc"'
    if standalone is None:
        probe = one(original("vk_exec_probe.c"), marker, marker + '\n#include "focused_texture_table_probe.inc"')
        marker = '    const int c0 = getenv("NX2NAVI_PROBE_FOCUSED_C0") != NULL;'
        sampler = original("focused_sampler_probe.inc")
    else:
        probe = one(original("vk_exec_probe.c"), "int probe_vkexec(void) {",
            '#include "focused_sampler_probe.inc"\n#include "focused_texture_table_probe.inc"\n\nint probe_vkexec(void) {')
        marker = "    uint64_t first = 0, last = 0;"
        sampler = standalone
    probe = one(probe, marker, """    if (getenv("NX2NAVI_PROBE_FOCUSED_TEXTURE_TABLE")) {
        int bad = focused_texture_table_test(b, guest);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
""" + marker)
    source("vk_exec_probe.c", probe)

    anchor = "void nvnp_nvnCommandBufferSetSamplerPool(Cpu *);"
    sampler = one(sampler, anchor, anchor + "\nvoid nvnp_nvnCommandBufferSetTexturePool(Cpu *);")
    anchor = """    uint8_t *end = record->cmd.cur;
    const p_set_pool tex_pool = {images};
    end = put(end, OP_SET_TEX_POOL, &tex_pool, sizeof tex_pool);
    record->cmd.cur = end;"""
    sampler = one(sampler, anchor, """    if (images) {
        Cpu pool = {.x = {(uintptr_t)&record->cmd, (uintptr_t)images}};
        nvnp_nvnCommandBufferSetTexturePool(&pool);
    }
    uint8_t *end = record->cmd.cur;""")
    source("focused_sampler_probe.inc", sampler)
    overrides["runtime/focused_texture_table_probe.inc"] = (HERE / "probe.inc").read_bytes()
    header = out / "focused_texture_table_spv.h"
    facts = runpy.run_path(str(HERE / "shader.py"))["generate"](header, WORKTREE)
    overrides["runtime/focused_texture_table_spv.h"] = header.read_bytes()

    if not replay:
        return facts
    draw = original("vk_exec_draw.c")
    anchor = "static VkDescriptorSet pool_sync_draw(VkExec *ex, const VkPipeInfo *info) {\n    plat_mutex_lock(&named_table_planning);"
    draw = one(draw, anchor, """static VkDescriptorSet pool_sync_draw(VkExec *ex, const VkPipeInfo *info) {
    extern void focused_texture_table_before_publish(RcRegistryPosition, VkPipelineBindPoint);
    focused_texture_table_before_publish(vk_exec_resource_position(), info->bind_point);
    plat_mutex_lock(&named_table_planning);""")
    source("vk_exec_draw.c", draw)
    planner = original("texture_table_draw.inc")
    anchor = "        int status = named_table_resolve(r->cut, ex, r->kinds, cell, &r->creation_budget);"
    planner = one(planner, anchor, """        extern int focused_texture_table_defer(uint32_t, int, RcRegistryPosition);
        extern void focused_texture_table_mark_deferred(void);
        int status;
        if (focused_texture_table_defer(cell->id, i && r->cells[0].resolved_view, r->position)) {
            focused_texture_table_mark_deferred();
            status = VK_TEXTURE_SAMPLE_DEFERRED;
        } else status = named_table_resolve(r->cut, ex, r->kinds, cell, &r->creation_budget);""")
    source("texture_table_draw.inc", planner)
    anchor = "static _Thread_local int tex_deferred;"
    texture = one(original("vk_texture.c"), anchor, anchor + """
void focused_texture_table_mark_deferred(void) { tex_deferred = 1; }
""")
    anchor = "        int capacity_failure;\n        if (!(e = create_tex(t, &k, tex_alias, &capacity_failure))) {"
    texture = one(texture, anchor, """        int capacity_failure = 0;
        extern int focused_texture_table_capacity_refusal(uint64_t);
        if (focused_texture_table_capacity_refusal((uintptr_t)t->mem)) {
            capacity_failure = 1;
            e = NULL;
        } else e = create_tex(t, &k, tex_alias, &capacity_failure);
        if (!e) {""")
    texture += """
uint64_t focused_texture_marks_state(const tex_t *t, int operation) {
    vk_texture_lock();
    TexKey key;
    make_key(t, &key);
    Tex *entry = nvn_hm_get(&by_key, &key);
    uint64_t result = 0;
    if (operation == 0) result = entry ? entry->samp_frame : 0;
    if (operation == 1) {
        if (entry && !entry->material && marks_reads >= 2 &&
            !__atomic_load_n(&vk_pool_marks_missed, __ATOMIC_RELAXED)) {
            // The small actual shader samples just two cells. Raise only the production scene-live
            // heuristic, which ordinarily expects 16. It must have returned two real readbacks.
            marks_live = 2;
            evict_disused(1);
            result = entry->retiring;
        }
    }
    if (operation == 2) result = !entry && nvn_hm_get(&holds, &key) != NULL;
    if (operation == 3) result = entry && !entry->retiring && !entry->material;
    if (operation == 4) {
        retire_sweep();
        result = nvn_hm_get(&by_key, &key) == NULL && nvn_hm_get(&holds, &key) != NULL;
    }
    vk_texture_unlock();
    return result;
}
"""
    source("vk_texture.c", texture)
    execute = original("vk_exec.c")
    if standalone is not None:
        marker = "    return ex->recorded - part_start;   // what the last part holds"
        execute = one(execute, marker, "    extern int focused_sampler_finish_recording(int, uint64_t);\n"
            "    return focused_sampler_finish_recording(ex->recorded - part_start, ex->fence);")
    for anchor in ("                    op_again(ex, h);",
                   "            vk_exec_pass_end(ex);\n            ex->rt_resolved = 0, ex->dirty = VK_EXEC_DIRTY_ALL;\n            vk_exec_draw_new_cb();"):
        at = len(anchor) - len(anchor.lstrip())
        pad = " " * at
        execute = one(execute, anchor, pad + "extern void focused_texture_table_replay(uint64_t);\n" +
            pad + "focused_texture_table_replay(ex->fence);\n" + anchor)
    source("vk_exec.c", execute)
    return facts

