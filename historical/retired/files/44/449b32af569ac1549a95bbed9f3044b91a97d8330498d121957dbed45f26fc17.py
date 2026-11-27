"""Compose the direct CPU texture changes over the verified playable sources."""

from pathlib import Path
import json

ROOT = Path(__file__).resolve().parent
BASE = ROOT / "baseline/runtime"
LANE = ROOT / "lane/runtime"


def replace(text, before, after):
    if text.count(before) != 1:
        raise ValueError(f"Expected one archived source location: {before[:140]!r}")
    return text.replace(before, after, 1)


texture = (BASE / "vk_texture.c").read_text(encoding="utf-8")
texture = replace(texture, '#include "resource_core_vma.h"',
                  '#include "resource_core_vma.h"\n#include "vk_cpu_sample.h"')
texture = replace(texture, '    uint64_t khash;               // hash of the descriptor key and view',
                  '    uint64_t cpu_sample_mapping;  // Original mapping cutoff of the direct CPU sample registration.\n'
                  '    uint64_t khash;               // hash of the descriptor key and view')
texture = replace(texture, 'static _Thread_local int tex_deferred;',
                  'static _Thread_local int tex_deferred;\nstatic _Thread_local int cpu_sample_creating;\n'
                  'static _Thread_local int cpu_sample_observing;\n'
                  'static _Thread_local RcRegistryResult cpu_sample_source_result;\n'
                  'static int cpu_sample_shape(const tex_t *t, const view_t *view);')
texture = replace(texture, '    if (acquired != RC_REGISTRY_OK || observed != RC_REGISTRY_OK) {',
                  '    if (cpu_sample_observing) cpu_sample_source_result = observed;\n'
                  '    if (acquired != RC_REGISTRY_OK || observed != RC_REGISTRY_OK) {')
texture = replace(texture, '    if (!texture_authority_current(r, &authority, vk_exec_resource_position())) {\n        resource_bridge.raced++;',
                  '    if (!texture_authority_current(r, &authority, vk_exec_resource_position())) {\n'
                  '        if (cpu_sample_observing) cpu_sample_source_result = RC_REGISTRY_STALE;\n'
                  '        resource_bridge.raced++;')
texture = replace(texture, '    if (content_early_prepare(e)) return e;',
                  '    if (!cpu_sample_creating && content_early_prepare(e)) return e;')
texture = replace(texture, '    int current = s->used && !s->finalized && s->cgen == agen[sinfo[id] & 0xffff];',
                  '    int cpu_sample = cpu_sample_shape(t, v);\n'
                  '    int current = s->used && !s->finalized && s->cgen == agen[sinfo[id] & 0xffff] &&\n'
                  '        (!cpu_sample || mem_mapping_range_unchanged((uintptr_t)t->mem, t->L.size, s->cpu_sample_mapping));')
texture = replace(texture, '    s->t = *t;\n    if (!s->used && id < VK_POOL_TEX)',
                  '    s->t = *t;\n    s->cpu_sample_mapping = cpu_sample ? mem_mapping_serial() : 0;\n'
                  '    if (!s->used && id < VK_POOL_TEX)')
texture = replace(texture, '// RESOURCE_SAMPLE_END\n',
                  '// RESOURCE_SAMPLE_END\n\n#include "vk_cpu_sample_source.inc"\n')
(LANE / "vk_texture.c").write_text(texture, encoding="utf-8", newline="\n")

draw = (BASE / "vk_exec_draw.c").read_text(encoding="utf-8")
draw = replace(draw, '#include "texture_resource.h"', '#include "texture_resource.h"\n#include "vk_cpu_sample.h"')
draw = replace(draw, 'typedef struct { uint64_t h, tok, authority; uint32_t gen; uint16_t type; SubRange r; } FmEnt;',
               'typedef struct { uint64_t h, tok, authority; uint32_t gen; uint16_t type; SubRange r; uint8_t cpu_disjoint; } FmEnt;')
draw = replace(draw, '            const FmEnt *entry = &memo[(h * 0x9E3779B97F4A7C15ull) >> 51];\n'
               '            if (entry->h != h || entry->type != r->type || !vk_texture_binding_current_locked(NVN_HANDLE_TEX(h), entry->r.image)) {',
               '            const FmEnt *entry = &memo[(h * 0x9E3779B97F4A7C15ull) >> 51];\n'
               '            int cpu_disjoint = r->type == 3 && vk_cpu_sample_feedback_disjoint_locked(NVN_HANDLE_TEX(h), ex);\n'
               '            if (cpu_disjoint || entry->cpu_disjoint) {\n'
               '                current = cpu_disjoint && entry->cpu_disjoint && entry->h == h && entry->type == r->type;\n'
               '                if (!current) break;\n'
               '                continue;\n'
               '            }\n'
               '            if (entry->h != h || entry->type != r->type || !vk_texture_binding_current_locked(NVN_HANDLE_TEX(h), entry->r.image)) {')
draw = replace(draw, '            FmEnt *f = &fm[(h * 0x9E3779B97F4A7C15ull) >> 51];\n'
               '            if (authority && f->authority == authority && memo && f->h == h && f->type == res[r].type && slot_still(&f->gen, f->tok, h, gen) &&',
               '            FmEnt *f = &fm[(h * 0x9E3779B97F4A7C15ull) >> 51];\n'
               '            if (res[r].type == 3) {\n'
               '                if (!locked) vk_texture_lock(), locked = 1;\n'
               '                if (vk_cpu_sample_feedback_disjoint_locked(NVN_HANDLE_TEX(h), ex)) {\n'
               '                    *f = (FmEnt){.h = h, .type = res[r].type, .cpu_disjoint = 1};\n'
               '                    continue;\n'
               '                }\n'
               '            }\n'
               '            if (!f->cpu_disjoint && authority && f->authority == authority && memo && f->h == h && f->type == res[r].type && slot_still(&f->gen, f->tok, h, gen) &&')
draw = replace(draw, 'typedef struct DrawCtx {',
               'typedef struct { VkCpuSampleRead read; uint32_t descriptor; } CpuDrawSample;\n\n'
               'typedef struct DrawCtx {\n    CpuDrawSample *cpu_samples;\n'
               '    uint32_t cpu_sample_count, cpu_sample_capacity;')
draw = replace(draw, '    free(dc_main.effect_read_workspace);',
               '    free(dc_main.cpu_samples); dc_main.cpu_samples = NULL; dc_main.cpu_sample_capacity = 0;\n'
               '    free(dc_main.effect_read_workspace);')
draw = replace(draw, '        free(ctx->effect_read_workspace);',
               '        free(ctx->cpu_samples); ctx->cpu_samples = NULL; ctx->cpu_sample_capacity = 0;\n'
               '        free(ctx->effect_read_workspace);')
draw = replace(draw, '// Writes the pipeline\'s sets from the bound state:',
               '#include "vk_cpu_sample_draw.inc"\n\n// Writes the pipeline\'s sets from the bound state:')
draw = replace(draw, '    uint64_t prep_bind_start = PC_BEGIN(cx);',
               '    cpu_sample_draw_release(cx);\n'
               '    int cpu_sample = cpu_sample_draw_candidate(ex, info);\n'
               '    uint64_t prep_bind_start = PC_BEGIN(cx);')
draw = replace(draw, '    int prep_mode = ex->tonemap_extent.width || exact_inputs ? 0 : resource_prep_mode();',
               '    int prep_mode = ex->tonemap_extent.width || exact_inputs || cpu_sample ? 0 : resource_prep_mode();')
draw = replace(draw, '    int skip = gfx && !recipe && !ex->tonemap_extent.width && !exact_inputs ? bind_skip_on() : 0, same = 0, was_valid = cx->B.res_valid;',
               '    int skip = gfx && !recipe && !ex->tonemap_extent.width && !exact_inputs && !cpu_sample ? bind_skip_on() : 0;\n'
               '    int same = 0, was_valid = cx->B.res_valid;\n'
               '    if (cpu_sample) cx->B.res_valid = 0;')
draw = replace(draw, '                for (uint32_t k = 0; k < cnt; k++) {\n                    if (pb_take(ex, b, nd + k, k, &o[k])) continue;\n                    int slot = r->slot + (int)k;\n                    uint64_t h = 0;\n                    if (img) h = slot >= 0 && slot < 32 ? ex->img[st][slot] : 0;\n                    else h = slot >= 0 && slot < 128 ? ex->tex[st][slot] : 0;',
               '                for (uint32_t k = 0; k < cnt; k++) {\n'
               '                    int slot = r->slot + (int)k;\n                    uint64_t h = 0;\n'
               '                    if (img) h = slot >= 0 && slot < 32 ? ex->img[st][slot] : 0;\n'
               '                    else h = slot >= 0 && slot < 128 ? ex->tex[st][slot] : 0;\n'
               '                    if (cpu_sample && h && cpu_sample_binding(b)) {\n'
               '                        if (!locked) vk_texture_lock(), locked = 1;\n'
               '                        VkTextureSampleStatus status = cpu_sample_bind_locked(ex, b, h, nd + k, &o[k]);\n'
               '                        if (status == VK_TEXTURE_SAMPLE_READY) {\n'
               '                            if (cx->pb_e && nd + k < PB_DESC) cx->pb_e->ok[nd + k] = 0;\n'
               '                            continue;\n'
               '                        }\n'
               '                        if (status == VK_TEXTURE_SAMPLE_DEFERRED) {\n'
               '                            vk_texture_unlock();\n'
               '                            cx->pb_e = NULL;\n'
               '                            PC_END(cx, prep_bind_start);\n'
               '                            return;\n'
               '                        }\n'
               '                        if (status == VK_TEXTURE_SAMPLE_UNAVAILABLE)\n'
               '                            rt_fatal("vk: original CPU sample unavailable at slot %d", NVN_HANDLE_TEX(h));\n'
               '                    }\n'
               '                    if (locked) vk_texture_unlock(), locked = 0;\n'
               '                    if (pb_take(ex, b, nd + k, k, &o[k])) continue;')
# Only the candidate inspection can add a lock before pb_take. The existing lock can span ordinary descriptor fills.
draw = replace(draw, '                    if (locked) vk_texture_unlock(), locked = 0;\n                    if (pb_take',
               '                    if (cpu_sample && locked && cx->pb_e) vk_texture_unlock(), locked = 0;\n                    if (pb_take')
issue = (
    '    vkCmdDrawIndirect(ex->cb, rec, at + 32, 1, sizeof(VkDrawIndirectCommand));',
    '    rec_draw_mesh(fn, ex->cb, d->count, 1, 1);',
    '    rec_draw_mesh_ind(fn, ex->cb, mesh_ring, at, 1, 12);',
    '        vkCmdDrawIndexed(ex->cb, 6 * q, inst, 0, 0, (uint32_t)d->base_instance);',
    '        vkCmdDrawIndexed(ex->cb, n + 1, inst, 0, 0, (uint32_t)d->base_instance);',
    '        vkCmdDraw(ex->cb, n, inst, first, (uint32_t)d->base_instance);',
    '    vkCmdDrawIndexed(ex->cb, (uint32_t)d->count, d->instances > 0 ? (uint32_t)d->instances : 1, 0, d->base_vertex,\n'
    '                     (uint32_t)d->base_instance);',
    '    vkCmdDrawIndexedIndirect(ex->cb, ip.buffer, ip.offset, 1, sizeof(VkDrawIndexedIndirectCommand));',
)
for command in issue:
    indent = command[:len(command) - len(command.lstrip())]
    draw = replace(draw, command, f'{indent}cpu_sample_before_draw(ex);\n{command}\n'
                   f'{indent}cpu_sample_draw_issued(ex);')
draw = replace(draw, '        if (drawing) cancel_unrecorded_writes(ex); \\\n',
               '        if (drawing) { cpu_sample_draw_release(ex->dc); cancel_unrecorded_writes(ex); } \\\n')
draw = replace(draw, '    if (drawing) cancel_unrecorded_writes(ex);\n',
               '    if (drawing) { cpu_sample_draw_release(ex->dc); cancel_unrecorded_writes(ex); }\n')
(LANE / "vk_exec_draw.c").write_text(draw, encoding="utf-8", newline="\n")

files = ["vk_texture.c", "vk_exec_draw.c", "vk_cpu_sample.h", "vk_cpu_sample_source.inc", "vk_cpu_sample_draw.inc"]
(ROOT / "lane.json").write_text(json.dumps({"files": ["runtime/" + path for path in files], "layout_changes": False},
                                         indent=2) + "\n", encoding="utf-8", newline="\n")
