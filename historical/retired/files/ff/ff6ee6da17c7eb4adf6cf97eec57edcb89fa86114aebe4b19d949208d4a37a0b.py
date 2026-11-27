from pathlib import Path
from hashlib import sha256
import json

build = Path('build')
prior = build/'resource-core-hybrid-mesh-range-capture'
out = build/'resource-core-hybrid-mesh-writer-capture'
baseline = prior/'baseline-fd6a1262/runtime'
draw = (prior/'integrated-inputs/6432c74906296625/lane/runtime/vk_exec_draw.c').read_text()
selection = (baseline/'vk_shader_buffer.inc').read_text()


def replace(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)

draw = replace(draw, '    uint64_t program_serial;\n    MeshArgumentRead *mesh_argument;', '''    uint64_t program_serial;
    const char *mesh_writer_gate;
    uint64_t mesh_writer_part;
    uint32_t mesh_writer_eval, mesh_writer_ranges;
    uint8_t mesh_writer_whole, mesh_writer_track;
    MeshArgumentRead *mesh_argument;''')
draw = replace(draw, '    uint32_t first_image=d->image_count;int attempt=0;\nretry:', '''    uint32_t first_image=d->image_count;int attempt=0;
    const int mesh_writer = d->program_serial == 4070 && op == OP_DRAW_MESH_IND && st == NVN_STAGE_MESH;
    const char **writer_gate = mesh_writer ? &d->mesh_writer_gate : NULL;
    const char *compat_gate = "shader-compatibility";
retry:''')
draw = replace(draw, '    if(!present) return;\n    if(!shader || pending) {', '''    if(!present) {
        if (writer_gate) *writer_gate = "shader-absent";
        return;
    }
    if(!shader || pending) {
        if (writer_gate) *writer_gate = pending ? "shader-pending" : "shader-unavailable";''')
draw = replace(draw, '    if(queried_tex || (vk_ctx()->mesh_fallback && (st==NVN_STAGE_TASK || st==NVN_STAGE_MESH)))goto compatibility;', '''    if(queried_tex || (vk_ctx()->mesh_fallback && (st==NVN_STAGE_TASK || st==NVN_STAGE_MESH))) {
        compat_gate = queried_tex ? "shader-texture-dependency" : "transformed-mesh";
        goto compatibility;
    }''')
draw = draw.replace('    if((write_class&RC_EFFECT_WRITES_UNKNOWN) || !gfx_shader_write_inventory_complete(shader))goto compatibility;', '''    if((write_class&RC_EFFECT_WRITES_UNKNOWN) || !gfx_shader_write_inventory_complete(shader)) {
        compat_gate = "shader-write-inventory";
        goto compatibility;
    }''')
draw = replace(draw, '    if(write_class || queried_img) {\n        GfxShaderAnswers actual_answers={0};', '''    if(write_class || queried_img) {
        compat_gate = "shader-image-inputs";
        GfxShaderAnswers actual_answers={0};''')
draw = replace(draw, '    if(!write_class){effect_stats.readonly_stages++;return;}', '''    if(!write_class){
        if (writer_gate) *writer_gate = "stage-classified-readonly";
        effect_stats.readonly_stages++;
        return;
    }''')
draw = replace(draw, '    if(!writes)return;\n    EffectInputCapture *c=calloc', '''    if(!writes) {
        if (writer_gate) *writer_gate = "no-reflected-storage-writes";
        return;
    }
    EffectInputCapture *c=calloc''')
draw = replace(draw, '    int complete=bindings_known && result==RC_EFFECT_COMPLETE && effect_output_ranges_valid(c,ranges,n);\n    if(complete) {', '''    int complete=bindings_known && result==RC_EFFECT_COMPLETE && effect_output_ranges_valid(c,ranges,n);
    if (writer_gate) {
        d->mesh_writer_eval = result;
        d->mesh_writer_ranges = (uint32_t)n;
        d->mesh_writer_whole = (uint8_t)whole;
        *writer_gate = !bindings_known ? "storage-capture" : result != RC_EFFECT_COMPLETE ? "effect-evaluation" :
            !complete ? "effect-range-validation" : n ? "exact-effects" : "no-evaluated-writes";
    }
    if(complete) {''')
draw = replace(draw, '                if (!v->native) shader_buffer_select(v, c->read_position, v->authority_size);', '''                if (!v->native) shader_buffer_select(v, c->read_position, v->authority_size, writer_gate);''')
draw = replace(draw, '''            if (!gpa && !whole && !transformed && effect_storage_whole(v, &scope) &&
                shader_buffer_select(v, c->read_position, scope)) effect_emit(d, v->addr, scope, RC_REGISTRY_BUFFER);''', '''            const int envelope = !gpa && !whole && !transformed && effect_storage_whole(v, &scope);
            if (writer_gate && v && !envelope && bindings_known && result != RC_EFFECT_COMPLETE)
                *writer_gate = gpa ? "physical-write-inventory" : whole ? "unknown-write-envelope" :
                    transformed ? "transformed-mesh" : "storage-range-envelope";
            if (envelope && shader_buffer_select(v, c->read_position, scope, writer_gate))
                effect_emit(d, v->addr, scope, RC_REGISTRY_BUFFER);''')
draw = replace(draw, 'compatibility:\n    d->image_count=first_image;d->shader[st]=NULL;', '''compatibility:
    if (writer_gate) *writer_gate = compat_gate;
    d->image_count=first_image;d->shader[st]=NULL;''')

selection = replace(selection, '''static int shader_buffer_select(EffectStorageCapture *storage, RcRegistryPosition at, uint64_t authority_size) {
    if (!storage || !storage->finite_direct || !storage->written) return 0;
    VkRegularDeviceRead read;
    if (!vk_regular_device_read(storage->addr, authority_size, &storage->span, at, &read)) return 0;''', '''static int shader_buffer_select(EffectStorageCapture *storage, RcRegistryPosition at, uint64_t authority_size,
                                const char **probe_gate) {
    if (probe_gate) *probe_gate = "storage-finite-direct";
    if (!storage || !storage->finite_direct || !storage->written) return 0;
    VkRegularDeviceRead read;
    if (probe_gate) *probe_gate = "native-provider";
    if (!vk_regular_device_read(storage->addr, authority_size, &storage->span, at, &read)) return 0;
    if (probe_gate) *probe_gate = read.interval.mapping ? "selection-allocation" :
        read.storage_kind == REGULAR_STORAGE_NATIVE_IMPORT ? "canonical-mapping-import" : "canonical-mapping";''')
selection = replace(selection, '    storage->authority_size = authority_size;\n    return 1;', '''    storage->authority_size = authority_size;
    if (probe_gate) *probe_gate = "selected";
    return 1;''')
selection = replace(selection, '            regular_device_bound(&read, REGULAR_DEVICE_SHADER_STORAGE, storage->binding);', '''            if (effect_current->mesh_writer_track && st == NVN_STAGE_MESH && storage->set == 0 && storage->binding == 5) {
                const uint64_t part = vk_regular_buffer_execute_use(read.owner, read.storage_kind, read.descriptor.buffer);
                regular_device_note_bound(&read, REGULAR_DEVICE_SHADER_STORAGE, storage->binding, part);
                vk_regular_device_owner_release(read.owner, read.storage_kind);
                effect_current->mesh_writer_part = part;
                rt_log("mesh-writer phase=issue scene=%llu ordinal=%llu part=%llu mapping=%llu backing=%llu allocation=%llu incarnation=%llu preserved=%u",
                       (unsigned long long)effect_current->position.scene, (unsigned long long)effect_current->position.ordinal,
                       (unsigned long long)part, (unsigned long long)selected->read.interval.mapping,
                       (unsigned long long)selected->read.interval.range.backing, (unsigned long long)selected->read.allocation,
                       (unsigned long long)selected->read.incarnation, selected->preserved);
            } else regular_device_bound(&read, REGULAR_DEVICE_SHADER_STORAGE, storage->binding);''')
draw = replace(draw, '            const VkDescriptorBufferInfo packed = range.packed;\n            rt_log("mesh-range', '''            const VkDescriptorBufferInfo packed = range.packed;
            EffectDeclaration *effect = effect_current;
            EffectInputCapture *inputs = effect ? effect->capture[NVN_STAGE_MESH] : NULL;
            EffectStorageCapture *storage = inputs ? effect_storage_find(inputs, 0, 5) : NULL;
            ShaderBufferSelection *selected = storage ? storage->native : NULL;
            if (effect) {
                const char *gate = effect->mesh_writer_gate ? effect->mesh_writer_gate : "not-attempted";
                const int exact = selected && mesh_range_descriptor_equal(packed, storage->descriptor);
                if (selected) {
                    gate = !exact ? "packed-mismatch" : !selected->bound ? "native-bind" :
                        !selected->preserved ? "native-preservation" : "admitted";
                    effect->mesh_writer_track = exact && selected->bound;
                }
                rt_log("mesh-writer phase=descriptor program=4070 scene=%llu ordinal=%llu read_ordinal=%llu "
                       "first_gate=%s evaluation=%u ranges=%u whole=%u robustness_alignment=%llu "
                       "narrowed=%d finite=%d native=%d bound=%d preserved=%d opaque_reasons=%u",
                       (unsigned long long)effect->position.scene, (unsigned long long)effect->position.ordinal,
                       (unsigned long long)position.ordinal, gate, effect->mesh_writer_eval, effect->mesh_writer_ranges,
                       effect->mesh_writer_whole, (unsigned long long)vk_caps.storage_write_alignment,
                       inputs ? inputs->narrowed : 0, storage ? storage->finite_direct : 0, selected != NULL,
                       selected ? selected->bound : 0, selected ? selected->preserved : 0, effect->opaque_reasons);
            }
            rt_log("mesh-range''')
draw = replace(draw, 'static void effect_gpa_completed(void *arg) {', '''static void mesh_writer_disposition(const EffectDeclaration *d, const char *state) {
    if (!d->mesh_writer_part) return;
    rt_log("mesh-writer phase=disposition scene=%llu ordinal=%llu part=%llu state=%s",
           (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
           (unsigned long long)d->mesh_writer_part, state);
}
static void mesh_writer_completed(void *arg) {
    mesh_writer_disposition(arg, "completed");
    free(arg);
}
static void mesh_writer_canceled(void *arg, int may_have_executed) {
    mesh_writer_disposition(arg, may_have_executed ? "unresolved" : "canceled");
    free(arg);
}
static void effect_gpa_completed(void *arg) {''')
draw = replace(draw, '    effect_gpa_trace(d, "completed");\n    free(d);', '    effect_gpa_trace(d, "completed");\n    mesh_writer_disposition(d, "completed");\n    free(d);')
draw = replace(draw, '    effect_gpa_trace(d, may_have_executed ? "unresolved" : "canceled");\n    free(d);', '    effect_gpa_trace(d, may_have_executed ? "unresolved" : "canceled");\n    mesh_writer_disposition(d, may_have_executed ? "unresolved" : "canceled");\n    free(d);')
draw = replace(draw, '        if (d->gpa) vk_gpa_write_cancel(d->gpa);\n        free(d);\n    }\n    resource_effects_release(commands);', '''        if (d->gpa) vk_gpa_write_cancel(d->gpa);
        if (d->mesh_writer_part)
            resource_effects_own_recorded(commands, d, mesh_writer_completed, mesh_writer_canceled);
        else free(d);
    }
    resource_effects_release(commands);''')

inputs = {f'runtime/{name}': data.encode() for name,data in (
    ('vk_exec_draw.c', draw), ('vk_shader_buffer.inc', selection))}
hashes = {name: sha256(data).hexdigest() for name,data in inputs.items()}
key = sha256(json.dumps(hashes, sort_keys=True).encode()).hexdigest()[:16]
lane = out/'integrated-inputs'/key
(lane/'lane/runtime').mkdir(parents=True, exist_ok=True)
for name, data in inputs.items():
    (lane/'lane'/name).write_bytes(data)
(lane/'lane.json').write_text(json.dumps({'layout_changes':False, 'files': list(inputs)})+'\n')
parent = json.loads((prior/'integrated-inputs/6432c74906296625/composition.json').read_text())['parent_exe_sha256']
(lane/'composition.json').write_text(json.dumps({'parent_exe_sha256':parent, 'effective_lane_sha256':hashes})+'\n')
builder = (prior/'build_candidate.py').read_text()
builder = replace(builder, 'NATIVE_PRIVATE = {\n', 'NATIVE_PRIVATE = {\n    "runtime/vk_shader_buffer.inc",\n')
(out/'build_candidate.py').write_text(builder)
print(lane)
print(json.dumps(hashes))
