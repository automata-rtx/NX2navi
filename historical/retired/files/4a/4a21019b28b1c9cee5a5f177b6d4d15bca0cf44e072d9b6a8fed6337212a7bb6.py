from pathlib import Path
from hashlib import sha256
import json

build = Path('build')
prior = build/'resource-core-hybrid-mesh-writer-capture'
out = build/'resource-core-hybrid-mesh-finite-writes'
baseline = prior/'baseline-fd6a1262/runtime'
draw = (baseline/'vk_exec_draw.c').read_text()
header = (baseline/'resource_core_effects.h').read_text()
shader_buffer = (baseline/'vk_shader_buffer.inc').read_text()
effects = (out/'offline/resource_core_effects.c').read_text()

def replace(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)

header = replace(header, 'int rc_effect_supported(const RcEffectProgram *program);',
'''int rc_effect_supported(const RcEffectProgram *program);
// This plan reads only immutable uniforms and covers writes in all functions.
int rc_effect_uniform_write_plan(const RcEffectProgram *program);''')
draw = replace(draw, '    int c0_ready;\n    VkUsnapLease lease[32];', '    int c0_ready, uniform_write_plan;\n    VkUsnapLease lease[32];')
draw = replace(draw, '        int slot=resources[i].slot;\n        if(!effect_capture_uniform(capture,slot)) return 0;', '''        int slot=resources[i].slot;
        // Only the driver-owned bank is immutable independently of guest
        // buffer aliases across all stages of this draw.
        if(capture->uniform_write_plan && slot != 0) return 0;
        if(!effect_capture_uniform(capture,slot)) return 0;''')
draw = replace(draw, '''    return effect_storage_input_read(capture,set,binding,offset,size,destination);
}''', '''    return !capture->uniform_write_plan && effect_storage_input_read(capture,set,binding,offset,size,destination);
}''')
draw = replace(draw, '''    if (!program || !rc_effect_supported(program)) return RC_EFFECT_UNKNOWN;
    DrawCtx *cx = capture->ex->dc;''', '''    if (!program || !rc_effect_supported(program)) return RC_EFFECT_UNKNOWN;
    capture->uniform_write_plan = rc_effect_uniform_write_plan(program);
    DrawCtx *cx = capture->ex->dc;''')
draw = replace(draw, '''    int gpa_unknown,gpa_declared,gpa_prepared,gpa_recorded;
};
// The allocation''', '''    int gpa_unknown,gpa_declared,gpa_prepared,gpa_recorded;
};
static int effect_range_trace(const EffectDeclaration *d) {
    static int target = -1;
    int serial = __atomic_load_n(&target, __ATOMIC_RELAXED);
    if (serial < 0) {
        serial = rt_knob("EFFECT_RANGE_TRACE_PROGRAM", "0");
        __atomic_store_n(&target, serial > 0 ? serial : 0, __ATOMIC_RELAXED);
    }
    return serial > 0 && d && d->program_serial == (uint64_t)serial;
}
// The allocation''')
draw = replace(draw, '''                resource_effects_add(d->commands,(RcSourceRange){1,v->addr+r->begin,r->size},
                    (RcSourceRange){1,v->addr,v->authority_size},RC_REGISTRY_BUFFER);''', '''                resource_effects_add(d->commands,(RcSourceRange){1,v->addr+r->begin,r->size},
                    (RcSourceRange){1,v->addr,v->authority_size},RC_REGISTRY_BUFFER);
                if (c->uniform_write_plan && effect_range_trace(d)) {
                    static unsigned rows;
                    if (__atomic_fetch_add(&rows, 1, __ATOMIC_RELAXED) < 24)
                        rt_log("resource-core effect-range declared program=%llu scene=%llu ordinal=%llu stage=%d "
                               "set=%u binding=%u address=%#llx begin=%llu size=%llu descriptor_size=%llu carrier=%d",
                               (unsigned long long)d->program_serial, (unsigned long long)d->position.scene,
                               (unsigned long long)d->position.ordinal, st, r->set, r->binding,
                               (unsigned long long)v->addr, (unsigned long long)r->begin,
                               (unsigned long long)r->size, (unsigned long long)v->descriptor.range, v->native != NULL);
                }''')
shader_buffer = replace(shader_buffer, '''            read.descriptor.range = storage->descriptor.range;
            regular_device_bound''', '''            read.descriptor.range = storage->descriptor.range;
            if (inputs->uniform_write_plan && effect_range_trace(effect_current)) {
                static unsigned rows;
                if (__atomic_fetch_add(&rows, 1, __ATOMIC_RELAXED) < 24)
                    rt_log("resource-core effect-range issued program=%llu scene=%llu ordinal=%llu stage=%u "
                           "set=%u binding=%u buffer=%p offset=%llu range=%llu narrowed=%d preserved=%u opaque=%d",
                           (unsigned long long)effect_current->program_serial,
                           (unsigned long long)effect_current->position.scene, (unsigned long long)effect_current->position.ordinal,
                           st, storage->set, storage->binding, (void *)read.descriptor.buffer,
                           (unsigned long long)read.descriptor.offset, (unsigned long long)read.descriptor.range,
                           inputs->narrowed, selected->preserved, resource_effects_is_opaque(effect_current->commands));
            }
            regular_device_bound''')

inputs = {f'runtime/{name}': data.encode() for name,data in (
    ('resource_core_effects.c', effects), ('resource_core_effects.h', header),
    ('vk_exec_draw.c', draw), ('vk_shader_buffer.inc', shader_buffer))}
hashes = {name: sha256(data).hexdigest() for name,data in inputs.items()}
key = sha256(json.dumps(hashes, sort_keys=True).encode()).hexdigest()[:16]
lane = out/'integrated-inputs'/key
(lane/'lane/runtime').mkdir(parents=True, exist_ok=True)
for name,data in inputs.items():
    (lane/'lane'/name).write_bytes(data)
(lane/'lane.json').write_text(json.dumps({'layout_changes':False, 'files': list(inputs)})+'\n')
(lane/'composition.json').write_text(json.dumps({'parent_exe_sha256':'fd6a1262b81f3278659169c75239e40998a355c6ecaf7342cb6b874a060293ac','effective_lane_sha256':hashes})+'\n')
builder = (prior/'build_candidate.py').read_text()
builder = replace(builder, 'OPTIONAL_UNITS = set()', "OPTIONAL_UNITS = {'resource_core_effects.c'}")
builder = replace(builder, 'NATIVE_PRIVATE = {\n', 'NATIVE_PRIVATE = {\n    "runtime/resource_core_effects.h",\n')
(out/'build_candidate.py').write_text(builder)
print(lane)
print(json.dumps(hashes))
