from hashlib import sha256
from pathlib import Path
import json

root=Path('build')
base=root/'resource-core-hybrid-player-fallback-log/inputs/runtime'
out=root/'resource-core-hybrid-fallback-scope-details'
changes={}
def get(name):
    if name not in changes:
        changes[name]=(base/name).read_text()
    return changes[name]
def rep(name, old, new):
    s=get(name)
    assert s.count(old)==1, (name,old)
    changes[name]=s.replace(old,new)

gates={
    'NONE':'not-classified',
    'COMPATIBILITY':'compatibility-dispatch',
    'UNKNOWN_INVENTORY':'uncertain-write-inventory',
    'NO_COMPANION':'no-reflected-companion-writes',
    'WRITE_CLASS':'unsupported-write-class',
    'GPA':'finite-gpa-unavailable',
    'EMISSION':'native-emission-identity',
    'HELPER':'additional-helper-write',
    'GPA_CAPTURE':'finite-gpa-capture-missing',
    'ORIGINAL_SHADER':'original-shader-capture-missing',
    'POOL':'pooled-writer',
    'INVENTORY':'shader-write-inventory-incomplete',
    'PASS':'unexpected-render-pass',
    'DESC_COUNT':'descriptor-count',
    'DESC_SHAPE':'writable-array-or-stage',
    'TABLE':'selected-gpa-table',
    'MISSING_BUFFER':'storage-buffer-no-original-output',
    'BUFFER_RANGE':'unbounded-storage-buffer',
    'CARRIER':'storage-buffer-selected-carrier',
    'AUTHORITY':'storage-buffer-authority-domain',
    'PLACEMENT':'storage-buffer-native-placement',
    'IMAGE':'selected-storage-image',
    'KIND':'writable-kind',
    'CLAIMS':'original-claims',
    'ALLOC':'scope-allocation',
    'ATTACH':'scope-registry-refused',
    'PART':'recording-part-unavailable',
    'GRAPHICS':'graphics-scope-unavailable',
}
tag=lambda shorthand:'VK_WRITER_GATE_'+shorthand
header='vk_fallback_report.h'
rep(header, '''enum { VK_FALLBACK_SHADER_NONE, VK_FALLBACK_SHADER_DECLARED, VK_FALLBACK_SHADER_PENDING,
       VK_FALLBACK_SHADER_UNAVAILABLE, VK_FALLBACK_SHADER_UNKEYED };''',
'''enum { VK_FALLBACK_SHADER_NONE, VK_FALLBACK_SHADER_DECLARED, VK_FALLBACK_SHADER_PENDING,
       VK_FALLBACK_SHADER_UNAVAILABLE, VK_FALLBACK_SHADER_UNKEYED, VK_FALLBACK_SHADER_BOUND };

typedef enum {
'''+''.join(f'    {tag(k)},\n' for k in gates)+'''    VK_WRITER_GATE_COUNT
} VkWriterScopeGate;''')
rep(header, '    uint8_t shader_key[32], shader_status;',
            '    uint8_t shader_key[32], shader_status, writer_gate;')

report='vk_fallback_report.inc'
rep(report, 'enum { VK_FALLBACK_ROWS = 48, VK_FALLBACK_INDEX = 128, VK_FALLBACK_REPORT_BYTES = 24576 };',
'''enum { VK_FALLBACK_ROWS = 56, VK_FALLBACK_INDEX = 128, VK_FALLBACK_REPORT_BYTES = 28672 };
static const uint8_t fallback_quota[VK_FALLBACK_KIND_COUNT] = {
    [VK_FALLBACK_WRITER_SCOPE] = 32,
    [VK_FALLBACK_STORAGE_PREDECESSOR] = 8,
    [VK_FALLBACK_HISTORICAL_VIEW] = 16,
};
static const char *const writer_gate_names[VK_WRITER_GATE_COUNT] = {
'''+''.join(f'    [{tag(k)}] = "{v}",\n' for k,v in gates.items())+'''};''')
rep(report, '''    unsigned slot = fallback_site_slot(&site);
    plat_mutex_lock(&fallback_report_lock);''', '''    if (site.writer_gate >= VK_WRITER_GATE_COUNT) site.writer_gate = VK_WRITER_GATE_NONE;
    if (!fallback_quota[site.kind]) {
        __atomic_add_fetch(&fallback_totals[site.kind], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&fallback_revision, 1, __ATOMIC_RELAXED);
        return;
    }
    unsigned slot = fallback_site_slot(&site);
    plat_mutex_lock(&fallback_report_lock);''')
rep(report, 'static uint32_t fallback_rows_used;',
'''static uint32_t fallback_rows_used;
static uint8_t fallback_kind_rows[VK_FALLBACK_KIND_COUNT];
static uint64_t fallback_writer_gates[VK_WRITER_GATE_COUNT];''')
rep(report, 'static int fallback_site_equal(VkFallbackSite a, VkFallbackSite b) {\n    return a.kind == b.kind && a.program == b.program && a.operation == b.operation &&',
'''static int fallback_has_shader(const VkFallbackSite *site) {
    return site->shader_status == VK_FALLBACK_SHADER_DECLARED || site->shader_status == VK_FALLBACK_SHADER_BOUND;
}

static uint64_t fallback_program_key(const VkFallbackSite *site) {
    // The first program serial is still useful for matching the session log,
    // but new serials of one known shader must not consume more report slots.
    return site->kind == VK_FALLBACK_WRITER_SCOPE && fallback_has_shader(site) ? 0 : site->program;
}

static int fallback_site_equal(VkFallbackSite a, VkFallbackSite b) {
    return a.kind == b.kind && fallback_program_key(&a) == fallback_program_key(&b) && a.operation == b.operation &&''')
rep(report, 'a.shader_stage == b.shader_stage && a.shader_status == b.shader_status &&',
            'a.shader_stage == b.shader_stage && a.shader_status == b.shader_status && a.writer_gate == b.writer_gate &&')
rep(report, '    const uint32_t words[] = {site->kind, (uint32_t)site->program, (uint32_t)(site->program >> 32),',
'''    const uint64_t program = fallback_program_key(site);
    const uint32_t words[] = {site->kind, (uint32_t)program, (uint32_t)(program >> 32),''')
rep(report, '        site->cell, site->reason, site->shader_stage, site->shader_status};',
            '        site->cell, site->reason, site->shader_stage, site->shader_status, site->writer_gate};')
rep(report, '    if (site->shader_status == VK_FALLBACK_SHADER_DECLARED)',
            '    if (fallback_has_shader(site))')
rep(report, '''    ++fallback_totals[site.kind];
    ++fallback_revision;''','''    __atomic_add_fetch(&fallback_totals[site.kind], 1, __ATOMIC_RELAXED);
    if (site.kind == VK_FALLBACK_WRITER_SCOPE) ++fallback_writer_gates[site.writer_gate];
    __atomic_add_fetch(&fallback_revision, 1, __ATOMIC_RELAXED);''')
rep(report, '''    else if (fallback_rows_used < VK_FALLBACK_ROWS) {
        fallback_rows[fallback_rows_used]''',
'''    else if (fallback_kind_rows[site.kind] < fallback_quota[site.kind]) {
        ++fallback_kind_rows[site.kind];
        fallback_rows[fallback_rows_used]''')
rep(report, "    if (fallback_writing || fallback_revision == fallback_written_revision ||",
    "    const uint64_t revision = __atomic_load_n(&fallback_revision, __ATOMIC_RELAXED);\n    if (fallback_writing || revision == fallback_written_revision ||")
rep(report, "    uint64_t revision = fallback_revision;\n", "")
rep(report, "    memcpy(totals, fallback_totals, sizeof totals);",
'''    for (uint32_t i = 0; i < VK_FALLBACK_KIND_COUNT; ++i)
        totals[i] = __atomic_load_n(&fallback_totals[i], __ATOMIC_RELAXED);''')
rep(report, '    uint64_t totals[VK_FALLBACK_KIND_COUNT], overflow[VK_FALLBACK_KIND_COUNT];',
'''    uint64_t totals[VK_FALLBACK_KIND_COUNT], overflow[VK_FALLBACK_KIND_COUNT], writer_gates[VK_WRITER_GATE_COUNT];''')
rep(report,'    memcpy(overflow, fallback_overflow, sizeof overflow);',
'''    memcpy(overflow, fallback_overflow, sizeof overflow);
    memcpy(writer_gates, fallback_writer_gates, sizeof writer_gates);''')
rep(report, '"Renderer fallback report v1\\n"', '"Renderer fallback report v2\\n"')
rep(report, '''        for (uint32_t i = 0; i < VK_FALLBACK_KIND_COUNT; ++i)
            used += (size_t)snprintf(text + used, sizeof text - used, "%s count=%llu unlisted=%llu\\n",
                fallback_kind_names[i], (unsigned long long)totals[i], (unsigned long long)overflow[i]);''', '''        for (uint32_t i = 0; i < VK_FALLBACK_KIND_COUNT; ++i) {
            if (!fallback_quota[i])
                used += (size_t)snprintf(text + used, sizeof text - used, "%s count=%llu totals-only=1\\n",
                    fallback_kind_names[i], (unsigned long long)totals[i]);
            else
                used += (size_t)snprintf(text + used, sizeof text - used, "%s count=%llu unlisted=%llu\\n",
                    fallback_kind_names[i], (unsigned long long)totals[i], (unsigned long long)overflow[i]);
        }''')
rep(report, '        for (uint32_t i = 0; i < count && sizeof text - used >= 400; ++i) {',
'''        for (uint32_t i = 0; i < VK_WRITER_GATE_COUNT; ++i)
            if (writer_gates[i])
                used += (size_t)snprintf(text + used, sizeof text - used, "shader-writer-gate gate=%s count=%llu\\n",
                    writer_gate_names[i], (unsigned long long)writer_gates[i]);
        for (uint32_t i = 0; i < count && sizeof text - used >= 400; ++i) {''')
rep(report, '            if (s->shader_status == VK_FALLBACK_SHADER_DECLARED)',
            '            if (fallback_has_shader(s))')
rep(report, '''"stage-unavailable", "key-unavailable"};''',
            '''"stage-unavailable", "key-unavailable", "bound"};''')
rep(report, '"shader_stage=%u shader=%s shader_status=%s\\n",',
            '"shader_stage=%u shader=%s shader_status=%s gate=%s\\n",')
rep(report, '                shader[0] ? shader : "-", states[s->shader_status]);',
'''                shader[0] ? shader : "-", states[s->shader_status],
                s->kind == VK_FALLBACK_WRITER_SCOPE ? writer_gate_names[s->writer_gate] : "-");''')

draw='vk_exec_draw.c'
rep(draw, '    uint8_t fallback_shader_stage, fallback_shader_status, fallback_shader_priority;',
'''    uint8_t fallback_shader_stage, fallback_shader_status, fallback_shader_priority;
    uint8_t writer_scope_gate, writer_scope_has_binding;
    uint32_t writer_scope_set, writer_scope_binding;''')
rep(draw, '''            VkFallbackSite site = {.kind=VK_FALLBACK_WRITER_SCOPE,.program=d->program_serial,
                .operation=d->opcode,.reason=d->opaque_reasons,''',
'''            const int dispatch = d->opcode == OP_DISPATCH || d->opcode == OP_DISPATCH_IND;
            VkWriterScopeGate gate = d->writer_scope_gate;
            if (!gate)
                gate = d->fallback ? VK_WRITER_GATE_COMPATIBILITY :
                    d->gpa_unknown ? VK_WRITER_GATE_UNKNOWN_INVENTORY :
                    !dispatch ? VK_WRITER_GATE_GRAPHICS : VK_WRITER_GATE_PART;
            VkFallbackSite site = {.kind=VK_FALLBACK_WRITER_SCOPE,.program=d->program_serial,
                .operation=d->opcode,.reason=d->opaque_reasons,.writer_gate=gate,
                .set=d->writer_scope_has_binding ? d->writer_scope_set : UINT32_MAX,
                .binding=d->writer_scope_has_binding ? d->writer_scope_binding : UINT32_MAX,''')

scope='vk_native_writer_set.inc'
rep(scope, '''static void physical_writer_trace(const EffectDeclaration *d, const char *reason, uint32_t buffer_count,''',
'''static void physical_writer_refuse(EffectDeclaration *d, VkWriterScopeGate gate, const VkPipeBinding *binding) {
    if (d->writer_scope_gate) return;
    d->writer_scope_gate = (uint8_t)gate;
    if (binding) {
        d->writer_scope_has_binding = 1;
        d->writer_scope_set = binding->set;
        d->writer_scope_binding = binding->binding;
    }
}

static void physical_writer_trace(const EffectDeclaration *d, const char *reason, uint32_t buffer_count,''')
rep(scope, '''    if (!d || !d->companion_writes || d->gpa_unknown ||
        (d->opcode != OP_DISPATCH && d->opcode != OP_DISPATCH_IND) ||
        d->fallback || d->physical_writes || !resource_effects_is_opaque(d->commands))
        return;''',
'''    if (!d || (d->opcode != OP_DISPATCH && d->opcode != OP_DISPATCH_IND) ||
        d->physical_writes || !resource_effects_is_opaque(d->commands))
        return;
    if (shader) fallback_writer_shader(d, NVN_STAGE_CS, shader, VK_FALLBACK_SHADER_BOUND, 4);
    if (d->fallback || d->gpa_unknown || !d->companion_writes) {
        physical_writer_refuse(d, d->fallback ? VK_WRITER_GATE_COMPATIBILITY :
            d->gpa_unknown ? VK_WRITER_GATE_UNKNOWN_INVENTORY : VK_WRITER_GATE_NO_COMPANION, NULL);
        return;
    }''')
rep(scope, '''    if (uses_gpa ? (d->opcode != OP_DISPATCH || !d->gpa_recorded || !d->gpa_count) :
                   (d->gpa_count || d->gpa_recorded || writes != RC_EFFECT_WRITES_BUFFER)) return;''',
'''    if (uses_gpa ? (d->opcode != OP_DISPATCH || !d->gpa_recorded || !d->gpa_count) :
                   (d->gpa_count || d->gpa_recorded || writes != RC_EFFECT_WRITES_BUFFER)) {
        physical_writer_refuse(d, uses_gpa ? VK_WRITER_GATE_GPA : VK_WRITER_GATE_WRITE_CLASS, NULL);
        return;
    }''')
rep(scope, '''        emission.epoch != vk_sync_graphics_queue_epoch()) return;''',
'''        emission.epoch != vk_sync_graphics_queue_epoch()) {
        physical_writer_refuse(d, VK_WRITER_GATE_EMISSION, NULL);
        return;
    }''')
rep(scope, '''    if (other_writes || (uses_gpa && (!base || !original || !original->narrowed)) ||
        !original || original->shader != shader || info->pool ||
        !gfx_shader_write_inventory_complete(shader) || ex->in_pass) {
        physical_writer_trace(d, "inventory-or-helper", 0, 0, 0, 0);
        return;
    }''',
'''    VkWriterScopeGate failure = other_writes ? VK_WRITER_GATE_HELPER :
        (uses_gpa && (!base || !original || !original->narrowed)) ? VK_WRITER_GATE_GPA_CAPTURE :
        (!original || original->shader != shader) ? VK_WRITER_GATE_ORIGINAL_SHADER : info->pool ? VK_WRITER_GATE_POOL :
        !gfx_shader_write_inventory_complete(shader) ? VK_WRITER_GATE_INVENTORY :
        ex->in_pass ? VK_WRITER_GATE_PASS : VK_WRITER_GATE_NONE;
    if (failure) {
        physical_writer_refuse(d, failure, NULL);
        physical_writer_trace(d, writer_gate_names[failure], 0, 0, 0, 0);
        return;
    }''')
rep(scope, '''    const char *failure = NULL;
    for (uint32_t i = 0, nd = 0; !failure && i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];''',
'''    const VkPipeBinding *failed_binding = NULL;
    for (uint32_t i = 0, nd = 0; !failure && i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];
        failed_binding = b;''')
for k in ('DESC_COUNT','DESC_SHAPE','TABLE','MISSING_BUFFER','BUFFER_RANGE','CARRIER','AUTHORITY','PLACEMENT','IMAGE','KIND'):
    s=get(scope)
    assert f'failure = "{gates[k]}"' in s
    changes[scope]=s.replace(f'failure = "{gates[k]}"',f'failure = {tag(k)}')
rep(scope, '''            &(PhysicalWriterInventory){d, members, count}))) failure = "original-claims";
    if (failure) {
        physical_writer_trace(d, failure, buffers, images, n, 0);''',
'''            &(PhysicalWriterInventory){d, members, count}))) {
        failure = VK_WRITER_GATE_CLAIMS;
        failed_binding = NULL;
    }
    if (failure) {
        physical_writer_refuse(d, failure, failed_binding);
        physical_writer_trace(d, writer_gate_names[failure], buffers, images, n, 0);''')
rep(scope, '''    if (!d->physical_writes) physical_writer_trace(d, "scope-allocation", buffers, images, n, 0);''',
'''    if (!d->physical_writes) {
        physical_writer_refuse(d, VK_WRITER_GATE_ALLOC, NULL);
        physical_writer_trace(d, writer_gate_names[VK_WRITER_GATE_ALLOC], buffers, images, n, 0);
    }''')
rep(scope, '''    if (status == RC_REGISTRY_OK) d->physical_writes = NULL; // The exact opaque writer now owns it.
    return status == RC_REGISTRY_OK;''',
'''    if (status == RC_REGISTRY_OK) d->physical_writes = NULL; // The exact opaque writer now owns it.
    else physical_writer_refuse(d, VK_WRITER_GATE_ATTACH, NULL);
    return status == RC_REGISTRY_OK;''')

inputs={f'runtime/{n}': sha256(s.encode()).hexdigest() for n,s in changes.items()}
key=sha256(json.dumps(inputs,sort_keys=True).encode()).hexdigest()[:16]
stage=out/'integrated-inputs'/key
(stage/'lane/runtime').mkdir(parents=True,exist_ok=True)
for name,text in changes.items():
    (stage/'lane/runtime'/name).write_bytes(text.encode())
(stage/'lane.json').write_text(json.dumps({'layout_changes':False,'files':list(inputs)})+'\n')
(stage/'composition.json').write_text(json.dumps({'parent_exe_sha256':'0065207baa1c687a629f2c172a07c81516aac86c5dd4d0eb0e5a5f89ba5896d4','effective_lane_sha256':inputs})+'\n')
print(stage)
