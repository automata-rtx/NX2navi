from hashlib import sha256
from pathlib import Path
import json

root = Path('build')
previous = root/'resource-core-hybrid-mesh-finite-writes'
out = root/'resource-core-hybrid-mesh-finite-writes-trace'
lane_in = previous/'integrated-inputs/9f9dd7700efe58ea'
draw = (lane_in/'lane/runtime/vk_exec_draw.c').read_text()

def replace(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)

draw = replace(draw, '''    int gpa_unknown,gpa_declared,gpa_prepared,gpa_recorded;
};
static int effect_range_trace''', '''    int gpa_unknown,gpa_declared,gpa_prepared,gpa_recorded;
    const char *range_trace_gate;
    uint32_t range_trace_count, range_trace_status;
};
static int effect_range_trace''')
draw = replace(draw, '''    static int target = -1;
    int serial = __atomic_load_n(&target, __ATOMIC_RELAXED);
    if (serial < 0) {
        serial = rt_knob("EFFECT_RANGE_TRACE_PROGRAM", "0");
        __atomic_store_n(&target, serial > 0 ? serial : 0, __ATOMIC_RELAXED);
    }
    return serial > 0 && d && d->program_serial == (uint64_t)serial;''', '''    static uint64_t target = UINT64_MAX;
    uint64_t serial = __atomic_load_n(&target, __ATOMIC_RELAXED);
    if (serial == UINT64_MAX) {
        const char *setting = cfg_get("NX2NAVI_EFFECT_RANGE_TRACE_PROGRAM");
        serial = 0;
        if (setting && setting[0] >= '0' && setting[0] <= '9') {
            char *end;
            uint64_t parsed = strtoull(setting, &end, 10);
            if (!*end && parsed < UINT64_MAX) serial = parsed;
        }
        __atomic_store_n(&target, serial, __ATOMIC_RELAXED);
    }
    return serial && d && d->program_serial == serial;''')
draw = replace(draw, '''    uint32_t first_image=d->image_count;int attempt=0;
retry:''', '''    uint32_t first_image=d->image_count;int attempt=0;
    const int range_trace = st == NVN_STAGE_MESH && op == OP_DRAW_MESH_IND && effect_range_trace(d);
    const char *trace_compat = "shader-compatibility";
retry:''')
draw = replace(draw, '''    if(!present) return;
    if(!shader || pending) {''', '''    if(!present) {
        if (range_trace) d->range_trace_gate = "shader-absent";
        return;
    }
    if(!shader || pending) {
        if (range_trace) d->range_trace_gate = pending ? "shader-pending" : "shader-unavailable";''')
draw = replace(draw, '''    if(queried_tex || (vk_ctx()->mesh_fallback && (st==NVN_STAGE_TASK || st==NVN_STAGE_MESH)))goto compatibility;''', '''    if(queried_tex || (vk_ctx()->mesh_fallback && (st==NVN_STAGE_TASK || st==NVN_STAGE_MESH))) {
        trace_compat = queried_tex ? "shader-texture-dependency" : "transformed-mesh";
        goto compatibility;
    }''')
draw = draw.replace('    if((write_class&RC_EFFECT_WRITES_UNKNOWN) || !gfx_shader_write_inventory_complete(shader))goto compatibility;', '''    if((write_class&RC_EFFECT_WRITES_UNKNOWN) || !gfx_shader_write_inventory_complete(shader)) {
        trace_compat = "shader-write-inventory";
        goto compatibility;
    }''')
draw = replace(draw, '''    if(write_class || queried_img) {
        GfxShaderAnswers actual_answers={0};''', '''    if(write_class || queried_img) {
        trace_compat = "shader-image-inputs";
        GfxShaderAnswers actual_answers={0};''')
draw = replace(draw, '    if(!write_class){effect_stats.readonly_stages++;return;}', '''    if(!write_class){
        if (range_trace) d->range_trace_gate = "stage-classified-readonly";
        effect_stats.readonly_stages++;
        return;
    }''')
draw = replace(draw, '    if(!writes)return;\n    EffectInputCapture *c=calloc', '''    if(!writes) {
        if (range_trace) d->range_trace_gate = "no-reflected-storage-writes";
        return;
    }
    EffectInputCapture *c=calloc''')
draw = replace(draw, '''    int complete=bindings_known && result==RC_EFFECT_COMPLETE && effect_output_ranges_valid(c,ranges,n);
    if(complete) {''', '''    int complete=bindings_known && result==RC_EFFECT_COMPLETE && effect_output_ranges_valid(c,ranges,n);
    if (range_trace) {
        const RcEffectProgram *program = gfx_shader_effects(shader);
        d->range_trace_status = result;
        d->range_trace_count = (uint32_t)n;
        d->range_trace_gate = !bindings_known ? "storage-capture" :
            !program ? "effect-program-missing" : !rc_effect_supported(program) ? "effect-program-unsupported" :
            !c->uniform_write_plan ? "no-uniform-write-plan" : c->input_refused ? "immutable-input-refused" :
            result != RC_EFFECT_COMPLETE ? "effect-evaluation" : !complete ? "effect-range-validation" :
            !n ? "no-evaluated-writes" : "declared";
    }
    if(complete) {''')
draw = replace(draw, '''compatibility:
    d->image_count=first_image;d->shader[st]=NULL;''', '''compatibility:
    if (range_trace) d->range_trace_gate = trace_compat;
    d->image_count=first_image;d->shader[st]=NULL;''')
anchor = '    rec_draw_mesh_ind(fn, ex->cb, argument ? argument->argument.page->buffer : mesh_ring, at, 1, 12);'
draw = replace(draw, anchor, anchor+'''
    if (effect_range_trace(effect_current)) {
        static unsigned rows;
        if (__atomic_fetch_add(&rows, 1, __ATOMIC_RELAXED) < 16) {
            EffectDeclaration *d = effect_current;
            const EffectInputCapture *capture = d->capture[NVN_STAGE_MESH];
            const uint8_t *key = ex->dc->B.st_valid && ex->dc->B.st.vs ? gfx_shader_key(ex->dc->B.st.vs) : NULL;
            char hex[65] = {0};
            if (key)
                for (unsigned i = 0; i < 32; ++i) snprintf(hex + 2*i, 3, "%02x", key[i]);
            const char *gate = d->range_trace_gate ? d->range_trace_gate : "stage-not-visited";
            if (capture && !strcmp(gate, "declared") && !capture->narrowed)
                gate = "narrowed-input-revoked";
            rt_log("resource-core effect-range mesh-draw program=%llu scene=%llu ordinal=%llu shader=%s "
                   "first_gate=%s evaluation=%u ranges=%u uniform_plan=%d c0=%d refused=%u "
                   "narrowed=%d opaque=%d reasons=%u",
                   (unsigned long long)d->program_serial, (unsigned long long)d->position.scene,
                   (unsigned long long)d->position.ordinal, key ? hex : "unkeyed", gate,
                   d->range_trace_status, d->range_trace_count, capture ? capture->uniform_write_plan : 0,
                   capture ? capture->c0_ready : 0, capture ? capture->input_refused : 0,
                   capture ? capture->narrowed : 0, resource_effects_is_opaque(d->commands), d->opaque_reasons);
        }
    }''')

inputs = {str(p.relative_to(lane_in/'lane').as_posix()): p.read_bytes()
          for p in (lane_in/'lane').rglob('*') if p.is_file()}
inputs['runtime/vk_exec_draw.c'] = draw.encode()
hashes = {name:sha256(data).hexdigest() for name,data in inputs.items()}
key = sha256(json.dumps(hashes,sort_keys=True).encode()).hexdigest()[:16]
lane = out/'integrated-inputs'/key
(lane/'lane/runtime').mkdir(parents=True,exist_ok=True)
for name,data in inputs.items():
    (lane/'lane'/name).write_bytes(data)
(lane/'lane.json').write_bytes((lane_in/'lane.json').read_bytes())
composition = json.loads((lane_in/'composition.json').read_text())
composition['effective_lane_sha256'] = hashes
(lane/'composition.json').write_text(json.dumps(composition)+'\n')
(out/'build_candidate.py').write_bytes((previous/'build_candidate.py').read_bytes())
print(lane)
print(hashes['runtime/vk_exec_draw.c'])
