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
    anchor = "static int sampler_record_begin(SamplerRecording *record, const pool_t *memory, const dpool_t *samplers) {"
    sampler = one(sampler, anchor, """static int sampler_record_begin_sized(SamplerRecording *record, const pool_t *memory,
                                      const dpool_t *samplers, uint64_t offset, uint64_t bytes) {""")
    sampler = one(sampler, "(uintptr_t)memory, 0, 65536", "(uintptr_t)memory, offset, bytes")
    anchor = "static uint64_t sampler_record_end(SamplerRecording *record) {"
    sampler = one(sampler, anchor, """static int sampler_record_begin(SamplerRecording *record, const pool_t *memory, const dpool_t *samplers) {
    return sampler_record_begin_sized(record, memory, samplers, 0, 65536);
}

""" + anchor)
    anchor = """static void sampler_draw_ops(SamplerRecording *record, const prog_t *program, const dpool_t *images,
                                 const tex_t *target, uint8_t *report) {"""
    sampler = one(sampler, anchor, """static void sampler_draw_clipped(SamplerRecording *record, const prog_t *program, const dpool_t *images,
                                     const tex_t *target, uint8_t *report, const p_scissor *clip, int preserve) {""")
    anchor = "    nvnp_nvnCommandBufferSetRenderTargets(&cpu);\n    end = record->cmd.cur;"
    sampler = one(sampler, anchor, """    nvnp_nvnCommandBufferSetRenderTargets(&cpu);
    // The synthetic records below bypass cmd_alloc. Give them real encoder backing before writing.
    extern void focused_sampler_reserve(cmd_t *, size_t);
    focused_sampler_reserve(&record->cmd, 8192);
    end = record->cmd.cur;""")
    anchor = "    end = put(end, OP_CLEAR_COLOR, &clear, sizeof clear);\n    p_viewports viewport = {.n = 1};"
    sampler = one(sampler, anchor, """    if (!preserve) end = put(end, OP_CLEAR_COLOR, &clear, sizeof clear);
    if (clip) end = put(end, OP_SCISSOR, clip, sizeof *clip);
    p_viewports viewport = {.n = 1};""")
    anchor = "    const p_draw fullscreen = {NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3, 0, 0};"
    sampler = one(sampler, anchor, """    extern int focused_effect_commands(const prog_t *, uint8_t *, uint8_t **);
    const int original_base = focused_effect_commands(program, report, &end);
    const p_draw fullscreen = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .first = 0, .count = 3, .base_instance = original_base};""")
    anchor = "static uint64_t sampler_probe_draw("
    sampler = one(sampler, anchor, """static void sampler_draw_ops(SamplerRecording *record, const prog_t *program, const dpool_t *images,
                                 const tex_t *target, uint8_t *report) {
    sampler_draw_clipped(record, program, images, target, report, NULL, 0);
}

""" + anchor)
    source("focused_sampler_probe.inc", sampler)
    source("nvn_api_cmd.c", original("nvn_api_cmd.c") + """

void focused_sampler_reserve(cmd_t *record, size_t bytes) { cmd_reserve(record, bytes); }
""")
    overrides["runtime/focused_texture_table_probe.inc"] = (HERE / "probe.inc").read_bytes()
    overrides["runtime/focused_texture_stress_probe.inc"] = (HERE / "stress.inc").read_bytes()
    inputs = HERE.parents[1] / "resource-core-hybrid-12f/effect-input-source"
    overrides["runtime/focused_texture_effect_probe.inc"] = (inputs / "probe_effect.inc").read_bytes()
    header = out / "focused_texture_table_spv.h"
    facts = runpy.run_path(str(HERE / "shader.py"))["generate"](header, WORKTREE)
    effect_header = out / "focused_table_effect_vertex_spv.h"
    runpy.run_path(str(inputs / "make_effect_shader.py"))["generate"](effect_header, WORKTREE)
    header.write_bytes(header.read_bytes() + b"\n" + effect_header.read_bytes())
    overrides["runtime/focused_texture_table_spv.h"] = header.read_bytes()

    if not replay:
        return facts
    draw = original("vk_exec_draw.c")
    anchor = "static int table_capacity_preflight(VkExec *ex, uint32_t opcode) {"
    draw = one(draw, anchor, anchor + """
    extern void focused_texture_table_before_publish(RcRegistryPosition, VkPipelineBindPoint);
    if (opcode == OP_DRAW) focused_texture_table_before_publish(vk_exec_resource_position(), VK_PIPELINE_BIND_POINT_GRAPHICS);""")
    anchor = """        if (named.failure == VK_TEXTURE_SAMPLE_DEFERRED) vk_texture_deferred_take();
        plat_mutex_unlock(&named_table_planning);
        vk_exec_turn();"""
    if anchor in draw:
        draw = one(draw, anchor, anchor + """
        extern void focused_texture_table_replay(uint64_t);
        focused_texture_table_replay(ex->fence);""")
    draw += """
void focused_texture_table_recycle_scratch(VkExec *ex, uint64_t point) {
    static int claimed;
    if (!point || !getenv(\"NX2NAVI_PROBE_TEXTURE_TABLE_EFFECT\") || !effect_current) return;
    if (claimed++) return;
    EffectInputCapture *capture = effect_current->capture[NVN_STAGE_VS];
    EffectStorageCapture *source = capture ? effect_storage_find(capture, 0, 2) : NULL;
    if (!capture || !capture->narrowed || !capture->c0_ready || !source || !source->immutable)
        rt_fatal(\"effect input fixture did not get the original C0 and readonly SSBO capture\");
    VkBuffer buffer;
    VkDeviceSize offset;
    uint8_t *scratch_bytes = scratch(ex, 4096, &buffer, &offset);
    memset(scratch_bytes, 0, 4096);
    RcRegistryPosition position = vk_exec_resource_position();
    rt_log(\"focused-texture-table: effect-scratch scene=%llu ordinal=%llu point=%llu original=%p original_offset=%llu scratch=%p scratch_offset=%llu c0=%p\",
        (unsigned long long)position.scene, (unsigned long long)position.ordinal, (unsigned long long)point,
        (void *)source->descriptor.buffer, (unsigned long long)source->descriptor.offset,
        (void *)buffer, (unsigned long long)offset, (void *)capture->uniform[0].buffer);
}
"""
    source("vk_exec_draw.c", draw)
    planner = original("texture_table_draw.inc")
    anchor = "        int status = named_table_resolve(r->cut, ex, r->kinds, cell, &r->creation_budget);"
    planner = one(planner, anchor, """        extern int focused_texture_table_defer(uint32_t, int, VkImage, RcRegistryPosition);
        extern void focused_texture_table_mark_deferred(void);
        int status;
        if (focused_texture_table_defer(cell->id, i && r->cells[0].resolved_view,
                                        i ? r->cells[0].views[2].image : VK_NULL_HANDLE, r->position)) {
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
void focused_texture_table_stress_snapshot(uint64_t dirty, uint32_t *materials, uint32_t *nodes) {
    vk_texture_lock();
    if (dirty) texture_table_source_changed_locked(dirty);
    uint32_t count = 0;
    for (const TextureUseNode *use = texture_table_view_materials.head; use; use = use->next) count++;
    if (count > *materials) *materials = count;
    if (texture_uses.nodes > *nodes) *nodes = texture_uses.nodes;
    vk_texture_unlock();
}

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
    anchor = "    vkCmdBeginRendering(ex->cb, &ri);"
    execute = one(execute, anchor, anchor + """
    extern void focused_texture_table_load_cut(RcRegistryPosition, const VkRenderingInfo *);
    focused_texture_table_load_cut(vk_exec_resource_position(), &ri);""")
    anchor = """                if (progressed) {
                    op_again(ex, h);
                    if (vk_texture_deferred_take() && !vk_exec_draw_prefix_requested(ex) &&
                        vk_exec_effects_prefix_unrecorded())
                        op_again(ex, h);
                }"""
    execute = one(execute, anchor, """                if (progressed) {
                    extern void focused_texture_table_prefix_mutate(RcRegistryPosition, uint64_t);
                    extern void focused_texture_table_replay(uint64_t);
                    extern void focused_texture_table_recycle_scratch(VkExec *, uint64_t);
                    focused_texture_table_recycle_scratch(ex, point);
                    focused_texture_table_prefix_mutate(vk_exec_resource_position(), point);
                    op_again(ex, h);
                    const int deferred = vk_texture_deferred_take();
                    const int requested = vk_exec_draw_prefix_requested(ex);
                    const int unrecorded = vk_exec_effects_prefix_unrecorded();
                    extern void focused_texture_table_retry_gate(RcRegistryPosition, int, int, int);
                    focused_texture_table_retry_gate(vk_exec_resource_position(), deferred, requested, unrecorded);
                    if (deferred && !requested && unrecorded) {
                        focused_texture_table_replay(ex->fence);
                        op_again(ex, h);
                    }
                }""")
    if standalone is not None:
        marker = "    return ex->recorded - part_start;   // what the last part holds"
        execute = one(execute, marker, "    extern int focused_sampler_finish_recording(int, uint64_t);\n"
            "    return focused_sampler_finish_recording(ex->recorded - part_start, ex->fence);")
    anchor = "            } else if (RW.n > 0 && vk_texture_deferred_take()) {\n                op_again(ex, h);"
    execute = one(execute, anchor, """            } else if (RW.n > 0 && vk_texture_deferred_take()) {
                extern void focused_texture_table_replay(uint64_t);
                focused_texture_table_replay(ex->fence);
                op_again(ex, h);""")
    anchor = "            vk_exec_pass_end(ex);\n            ex->rt_resolved = 0, ex->dirty = VK_EXEC_DIRTY_ALL;\n            vk_exec_draw_new_cb();"
    execute = one(execute, anchor, """            extern void focused_texture_table_replay(uint64_t);
            focused_texture_table_replay(ex->fence);
""" + anchor)
    source("vk_exec.c", execute)
    return facts

