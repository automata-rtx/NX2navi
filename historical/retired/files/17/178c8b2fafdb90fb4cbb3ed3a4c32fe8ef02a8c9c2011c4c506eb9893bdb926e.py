from hashlib import sha256
import json
from pathlib import Path

build = Path('build')
prior = build/'resource-core-hybrid-mesh-finite-writes-trace'
out = build/'resource-core-hybrid-renderer-fallbacks'
base = prior/'inputs/runtime'
fallback_src = out/'offline'
changes = {}

def load(name):
    if name not in changes:
        changes[name] = (base/name).read_text()
    return changes[name]

def change(name, old, new):
    text = load(name)
    assert text.count(old) == 1, (name,old)
    changes[name] = text.replace(old,new)

draw = 'vk_exec_draw.c'
change(draw, '#include "vk_native_effects.h"', '''#include "vk_native_effects.h"
#include "vk_fallback_report.h"''')
change(draw, '#include "replay_work_trace.h"', """#include "replay_work_trace.h"

#include "vk_fallback_report.inc" """.rstrip())
change(draw, '    VkComputeStorageWrite compute_writes[8];', '''    VkComputeStorageWrite compute_writes[8];
    struct {
        VkImage image;
        uint32_t set, binding, format, width, height, depth;
    } compute_declines[8];
    uint32_t compute_decline_count;''')
change(draw, '    cx->compute_write_count = 0;\n    cx->compute_read_count = 0;', '''    cx->compute_write_count = 0;
    cx->compute_decline_count = 0;
    cx->compute_read_count = 0;''')
change(draw, '    const ResourceNativeEmission emitted_native = resource_effects_native_emission(d->commands);',
       '''    const ResourceNativeEmission emitted_native = resource_effects_native_emission(d->commands);
    int scoped_shader_write = 0;''')
change(draw, '''            const int physical_recorded = d->physical_writes && d->physical_writer_part == part &&
                attach_reflected_writer_scope(d);''', '''            const int physical_recorded = d->physical_writes && d->physical_writer_part == part &&
                attach_reflected_writer_scope(d);
            scoped_shader_write = physical_recorded;''')
change(draw, '                    if (status != RC_REGISTRY_OK) vk_gpa_footprint_release(scope);\n                    if (rt_knob("EFFECT_ORIGIN_TRACE", "0")) {',
       '''                    if (status != RC_REGISTRY_OK) vk_gpa_footprint_release(scope);
                    else scoped_shader_write = 1;
                    if (rt_knob("EFFECT_ORIGIN_TRACE", "0")) {''')
change(draw, '    if (d == effect_current && resource_effects_was_emitted(d->commands))\n        vk_exec_continuation_issued(d->position, d->opcode);',
       '''    if (d == effect_current && resource_effects_was_emitted(d->commands)) {
        const int shader = d->opcode == OP_DRAW || d->opcode == OP_DRAW_IDX || d->opcode == OP_DRAW_IDX_IND ||
            d->opcode == OP_DRAW_MESH || d->opcode == OP_DRAW_MESH_IND ||
            d->opcode == OP_DISPATCH || d->opcode == OP_DISPATCH_IND;
        if (shader && d->program_serial && d->possible_linear_writes && !scoped_shader_write &&
            resource_effects_is_opaque(d->commands))
            vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_WRITER_SCOPE,
                .program=d->program_serial,.operation=d->opcode,.reason=d->opaque_reasons},
                d->position.scene,d->position.ordinal);
        vk_exec_continuation_issued(d->position, d->opcode);
    }''')
change(draw, '''static void effect_stats_collect(void) {
    const uint64_t frame''', '''static void effect_stats_collect(void) {
    const uint64_t frame''') if False else None
change(draw, 'static void effect_stats_collect(void) {\n', '''static void effect_stats_collect(void) {
    fallback_report_frame(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
''')


change(draw, '''    uint32_t range_trace_count, range_trace_status;
};''', '''    uint32_t range_trace_count, range_trace_status;
    const GfxShader *fallback_shader;
    uint8_t fallback_shader_stage, fallback_shader_status, fallback_shader_priority;
};
static void fallback_writer_shader(EffectDeclaration *d, int stage, const GfxShader *shader,
                                   uint8_t status, uint8_t priority) {
    if (priority <= d->fallback_shader_priority) return;
    d->fallback_shader = shader;
    d->fallback_shader_stage = (uint8_t)stage;
    d->fallback_shader_status = status;
    d->fallback_shader_priority = priority;
}''')
change(draw, '''    if(!shader || pending) {
        if (range_trace) d->range_trace_gate = pending ? "shader-pending" : "shader-unavailable";''',
'''    if(!shader || pending) {
        fallback_writer_shader(d, st, NULL, pending ? VK_FALLBACK_SHADER_PENDING : VK_FALLBACK_SHADER_UNAVAILABLE, 2);
        if (range_trace) d->range_trace_gate = pending ? "shader-pending" : "shader-unavailable";''')
change(draw, '''    d->companion_writes |= !!(write_class & (RC_EFFECT_WRITES_BUFFER | RC_EFFECT_WRITES_IMAGE));''',
'''    if (write_class & (RC_EFFECT_WRITES_BUFFER | RC_EFFECT_WRITES_GPA))
        fallback_writer_shader(d, st, shader, VK_FALLBACK_SHADER_DECLARED, 1);
    d->companion_writes |= !!(write_class & (RC_EFFECT_WRITES_BUFFER | RC_EFFECT_WRITES_IMAGE));''')
change(draw, '''compatibility:
    if (range_trace) d->range_trace_gate = trace_compat;''',
'''compatibility:
    fallback_writer_shader(d, st, shader, shader ? VK_FALLBACK_SHADER_DECLARED : VK_FALLBACK_SHADER_UNAVAILABLE,
                           shader ? 3 : 2);
    if (range_trace) d->range_trace_gate = trace_compat;''')
change(draw, '''        if (shader && d->program_serial && d->possible_linear_writes && !scoped_shader_write &&
            resource_effects_is_opaque(d->commands))
            vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_WRITER_SCOPE,
                .program=d->program_serial,.operation=d->opcode,.reason=d->opaque_reasons},
                d->position.scene,d->position.ordinal);''',
'''        if (shader && d->program_serial && d->possible_linear_writes && !scoped_shader_write &&
            resource_effects_is_opaque(d->commands) && fallback_report_enabled()) {
            VkFallbackSite site = {.kind=VK_FALLBACK_WRITER_SCOPE,.program=d->program_serial,
                .operation=d->opcode,.reason=d->opaque_reasons,
                .shader_stage=d->fallback_shader_priority ? d->fallback_shader_stage : UINT32_MAX,
                .shader_status=d->fallback_shader_status};
            if (d->fallback_shader) {
                const uint8_t *key = gfx_shader_key(d->fallback_shader);
                if (key) memcpy(site.shader_key, key, sizeof site.shader_key);
                else site.shader_status = VK_FALLBACK_SHADER_UNKEYED;
            }
            vk_fallback_report_note(site,d->position.scene,d->position.ordinal);
        }''')

scope='vk_native_writer_set.inc'
change(scope, '''    if (uses_gpa ? (d->opcode != OP_DISPATCH || !d->gpa_recorded || !d->gpa_count) :
                   (d->gpa_count || d->gpa_recorded || writes != RC_EFFECT_WRITES_BUFFER)) return;''',
       '''    const int image_only = writes == RC_EFFECT_WRITES_IMAGE;
    if (uses_gpa ? (d->opcode != OP_DISPATCH || !d->gpa_recorded || !d->gpa_count) :
                   (d->gpa_count || d->gpa_recorded || (writes != RC_EFFECT_WRITES_BUFFER && !image_only))) return;''')
change(scope, '''    if (other_writes || (uses_gpa && (!base || !original || !original->narrowed)) ||
        !original || original->shader != shader || info->pool ||
        !gfx_shader_write_inventory_complete(shader) || ex->in_pass) {''',
       '''    // An image-only stage retains its exact reflected images without a
    // buffer capture. The selected shader and the image checks below still
    // have to cover every write in this command.
    const int original_stage = image_only ? d->shader[NVN_STAGE_CS] == shader :
        original && original->shader == shader;
    if (other_writes || (uses_gpa && (!base || !original || !original->narrowed)) ||
        !original_stage || info->pool || !gfx_shader_write_inventory_complete(shader) || ex->in_pass) {''')
change(scope, '''            EffectStorageCapture *selected = effect_storage_find(original, b->set, b->binding);
            uint32_t added''', '''            if (!original) { failure = "storage-buffer-no-original-output"; break; }
            EffectStorageCapture *selected = effect_storage_find(original, b->set, b->binding);
            uint32_t added''')

plane='vk_native_image_plane.h'
change(plane, '    uint64_t registration, topology;\n} VkComputeStorageWrite;',
       '    uint64_t registration, topology;\n    int predecessor_missing;\n} VkComputeStorageWrite;')
storage_texture='vk_compute_storage_texture.inc'
change(storage_texture, '''        uint64_t fence, VkComputeStorageWrite *out) {
    const RcRegistryPosition read''', '''        uint64_t fence, VkComputeStorageWrite *out) {
    out->predecessor_missing = 0;
    const RcRegistryPosition read''')
change(storage_texture, '''            if (!vk_native_compute_storage_ready(&write,&prior,&seed)) decline = "predecessor";
            else if (topology != vk_native_effect_topology()) decline = "mapping-changed-before-binding";
            else *out = (VkComputeStorageWrite){write,prior,seed,sinfo[id] >> 16,topology};''',
       '''            if (!vk_native_compute_storage_ready(&write,&prior,&seed)) {
                out->predecessor_missing = 1;
                decline = "predecessor";
            } else if (topology != vk_native_effect_topology()) decline = "mapping-changed-before-binding";
            else *out = (VkComputeStorageWrite){write,prior,seed,sinfo[id] >> 16,topology,0};''')

storage_draw='vk_compute_storage_draw.inc'
change(storage_draw, '''            cx->compute_write_count++;
        }
    }
}''', '''            cx->compute_write_count++;
        } else if (exact && out->predecessor_missing &&
                   cx->compute_decline_count < sizeof cx->compute_declines / sizeof cx->compute_declines[0]) {
            const VkTexImage *shape = &capture->image;
            cx->compute_declines[cx->compute_decline_count++] = (typeof(cx->compute_declines[0])){
                image, b->set, b->binding, format, shape->width, shape->height, shape->depth};
        }
    }
}''')
change(storage_draw, '''           rc_registry_position_valid(seed) ? "preserved-seed" : "opaque-native",''',
       '''           rc_registry_position_valid(seed) ? "preserved-seed" : "native-only",''')
change(storage_draw, '''        const VkComputeStorageRead *held = &cx->compute_reads[i];
        compute_storage_trace''', '''        const VkComputeStorageRead *held = &cx->compute_reads[i];
        if (!rc_registry_position_valid(held->producer.initialized)) {
            const VkTexImage *shape = &held->plane.recipe;
            const RcRegistryPosition read = vk_exec_resource_position();
            vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_UNPROVEN_IMAGE_COVERAGE,
                .program=ex->prog->serial,.operation=OP_DISPATCH,.set=cx->compute_read_set[i],
                .binding=cx->compute_read_binding[i],.format=shape->format,.width=shape->width,
                .height=shape->height,.depth=shape->depth}, read.scene,read.ordinal);
        }
        compute_storage_trace''')
change(storage_draw, '''static int compute_storage_output_issued(VkExec *ex, VkImage image) {
    DrawCtx *cx = ex->dc;
    for (uint32_t i = 0; i < cx->compute_write_count;''', '''static int compute_storage_output_issued(VkExec *ex, VkImage image) {
    DrawCtx *cx = ex->dc;
    for (uint32_t i = 0; i < cx->compute_decline_count; ++i) {
        const typeof(cx->compute_declines[0]) *decline = &cx->compute_declines[i];
        if (decline->image != image) continue;
        const RcRegistryPosition read = vk_exec_resource_position();
        vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_STORAGE_PREDECESSOR,
            .program=ex->prog->serial,.operation=OP_DISPATCH,.set=decline->set,.binding=decline->binding,
            .format=decline->format,.width=decline->width,.height=decline->height,.depth=decline->depth},
            read.scene,read.ordinal + 1);
    }
    for (uint32_t i = 0; i < cx->compute_write_count;''')

table='texture_table_draw.inc'
change(table, '''    uint8_t resolved_view, retry, cold;
} TextureTableCell;''', '''    uint8_t resolved_view, retry, cold;
    uint32_t history_standins, history_format;
} TextureTableCell;''')
change(table, '    cell->retry = 0;\n    cell->cold = 0;\n    named_table_reason',
       '''    cell->retry = 0;
    cell->cold = 0;
    cell->history_standins = 0;
    named_table_reason''')
change(table, '        if (!selected->view) *selected = (TextureTableView){.view = named_table_default(kind)};',
       '''        if (!selected->view) {
            *selected = (TextureTableView){.view = named_table_default(kind)};
            if (sample.outcome == VK_TEXTURE_TABLE_HISTORY_UNAVAILABLE) {
                cell->history_standins |= 1u << kind;
                cell->history_format = sample.format;
            }
        }''')
change(table, '''    named_table.installed = 1;
    for (uint32_t i = 0; i < r->count; i++) {
        TextureTableCell *cell = &r->cells[i];
        for''', '''    named_table.installed = 1;
    for (uint32_t i = 0; i < r->count; i++) {
        TextureTableCell *cell = &r->cells[i];
        for (uint32_t missing = cell->history_standins; missing; missing &= missing - 1) {
            RcRegistryPosition at = vk_exec_resource_position();
            vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_HISTORICAL_VIEW,
                .program=ex->prog ? ex->prog->serial : 0,.cell=cell->id,
                .format=cell->history_format,.binding=(uint32_t)__builtin_ctz(missing)}, at.scene,at.ordinal);
        }
        for''')

xfer='vk_exec_xfer.c'
change(xfer, '#include "vk_native_effects.h"', '''#include "vk_native_effects.h"
#include "vk_fallback_report.h"''') if '#include "vk_native_effects.h"' in load(xfer) else change(xfer, '#include "vk_exec.h"', '''#include "vk_exec.h"
#include "vk_fallback_report.h"''')
change(xfer, '''    if (pair.destination.image && rt_knob("NATIVE_TRANSFER_TRACE", "0")) {''',
       '''    if (pair.destination.image) {
        const RcRegistryPosition read = vk_exec_resource_position();
        vk_fallback_report_note((VkFallbackSite){.kind=VK_FALLBACK_IMAGE_COPY_CUSTODY,
            .operation=OP_COPY_T2T,.format=s.img->format,.width=cp.extent.width,
            .height=cp.extent.height,.depth=cp.extent.depth}, read.scene,read.ordinal + 1);
    }
    if (pair.destination.image && rt_knob("NATIVE_TRANSFER_TRACE", "0")) {''')
for name in ('vk_fallback_report.h','vk_fallback_report.inc'):
    changes[name]=(fallback_src/name).read_text()

hashes={f'runtime/{n}':sha256(s.encode()).hexdigest() for n,s in changes.items()}
key = sha256(json.dumps(hashes,sort_keys=True).encode()).hexdigest()[:16]
lane = out/'integrated-inputs'/key
(lane/'lane/runtime').mkdir(parents=True,exist_ok=True)
for name,text in changes.items():
    (lane/'lane/runtime'/name).write_bytes(text.encode())
(lane/'lane.json').write_text(json.dumps({'layout_changes':False,'files':list(hashes)})+'\n')
identity=json.loads((prior/'verified-build.json').read_text())
sha=identity['sha256']
(lane/'composition.json').write_text(json.dumps({'parent_exe_sha256':sha,'effective_lane_sha256':hashes})+'\n')
builder=(prior/'build_candidate.py').read_text()
builder=builder.replace("BASELINE = OUT / 'baseline-fd6a1262'",
    f"FALLBACK_PARENT = OUT.parent / '{prior.name}'\nFALLBACK_SHA = '{sha}'\nBASELINE = OUT / 'baseline-{sha[:8]}'")
builder=builder.replace("NATIVE_UNITS = {'vk_exec_draw.c'}",
                        "NATIVE_UNITS = {'vk_exec_draw.c', 'vk_texture.c', 'vk_memory.c'}")
builder=builder.replace("OPTIONAL_UNITS = {'resource_core_effects.c'}","OPTIONAL_UNITS = {'vk_texture.c', 'vk_exec_xfer.c'}")
builder=builder.replace('with ZipFile(KEY_CAPTURE_PARENT / "source-overlay.zip") as archive:',
    'with ZipFile(FALLBACK_PARENT / "source-overlay.zip") as archive:')
builder=builder.replace('{"exe_sha256": KEY_CAPTURE_SHA, "inputs": expected}', '{"exe_sha256": FALLBACK_SHA, "inputs": expected}')
builder=builder.replace('check_runnable(KEY_CAPTURE_PARENT, KEY_CAPTURE_SHA)','check_runnable(FALLBACK_PARENT, FALLBACK_SHA)')
builder=builder.replace('"parent": KEY_CAPTURE_SHA, "lane": lane','"parent": FALLBACK_SHA, "lane": lane')
builder=builder.replace('"parent_exe_sha256": KEY_CAPTURE_SHA, "artifact_root"','"parent_exe_sha256": FALLBACK_SHA, "artifact_root"')
builder=builder.replace('    control = previous["baseline_link_control"]',
    f'''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, FALLBACK_PARENT, FALLBACK_SHA,
        "{identity['input_manifest_sha256']}", "{identity['archive_sha256']}", KEY_CAPTURE_SHA)
    control = previous["baseline_link_control"]''')
builder=builder.replace('"vk_contact.c", "vk_dlaa.c", "resource_core_registry.c",',
                        '"vk_contact.c", "vk_dlaa.c", "resource_core_registry.c", "resource_core_effects.c",')
(out/'build_candidate.py').write_text(builder)
print(lane)
print(*changes)
