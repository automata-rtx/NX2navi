from pathlib import Path
from difflib import unified_diff
from hashlib import sha256
import json
base=Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/diagnostic-next7-ordered-ubo-gpa-material/archived-input')
stage=Path('build/private-gpa-definite/native-attribution')
patch=[]; manifest={}
def edit(name, changes):
    source=(base/name).read_bytes()
    before=source.decode().replace('\r\n','\n')
    after=before
    for old,new in changes:
        assert after.count(old)==1,(name,old,after.count(old))
        after=after.replace(old,new,1)
    data=(after.replace('\n','\r\n') if b'\r\n' in source else after).encode()
    (stage/name).write_bytes(data)
    patch.extend(unified_diff(source.decode().splitlines(True),data.decode().splitlines(True),'a/'+name,'b/'+name))
    manifest[name]={'before':sha256(source).hexdigest(),'after':sha256(data).hexdigest()}

edit('runtime/vk_exec_draw.c',[
('''    const VkExecDispatch *dispatch = dispatch_current;
    EffectDeclaration *d = effect_current;
    if (!d || !d->gpa_prepared || d->gpa_stage != NVN_STAGE_CS || d->gpa_unknown || !d->gpa_count ||''',
'''    const VkExecDispatch *dispatch = dispatch_current;
    EffectDeclaration *d = effect_current;
    const int trace = cfg_get("NX2NAVI_PROBE_ORDERED_UBO_MERGE") != NULL;
    if (trace && d && d->gpa) {
        const EffectInputCapture *input = d->capture[NVN_STAGE_CS];
        rt_log("vk: GPA donor writer %llu/%llu program %llu scope %d/%u unknown %d ranges %u paired %d "
               "narrowed %d module %d selected %d/%d/%d dims %u,%u,%u",
               (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
               (unsigned long long)d->program_serial, d->gpa_prepared, d->gpa_stage, d->gpa_unknown, d->gpa_count,
               input && input->mirrored_gpa, input && input->narrowed, info->compute_effect_shader == shader,
               dispatch && dispatch->payload == payload, dispatch && dispatch->pipeline == pipeline,
               dispatch && dispatch->info == info, (unsigned)payload->x, (unsigned)payload->y, (unsigned)payload->z);
    }
    if (!d || !d->gpa_prepared || d->gpa_stage != NVN_STAGE_CS || d->gpa_unknown || !d->gpa_count ||'''),
('''    const GfxShaderRes *binding = d->gpa_binding;
    if (!capture || !capture->narrowed || !capture->mirrored_gpa || capture->shader != shader ||
        binding->cbuf_slot''','''    const GfxShaderRes *binding = d->gpa_binding;
    if (trace)
        rt_log("vk: GPA donor selected binding cb %u set %u binding %u expected %u/%u exact read %d",
               (unsigned)binding->cbuf_slot, (unsigned)binding->set, (unsigned)binding->binding,
               capture ? capture->gpa_set : UINT32_MAX, capture ? capture->gpa_binding : UINT32_MAX,
               capture && !rc_registry_position_compare(dispatch->read_position, capture->read_position));
    if (!capture || !capture->narrowed || !capture->mirrored_gpa || capture->shader != shader ||
        binding->cbuf_slot'''),
('''            vk_gpa_write_record_definite(d->gpa, d->gpa_effects, d->gpa_count);
            return;
        }
    }
}''','''            if (trace) rt_log("vk: GPA donor passed actual compute descriptor selection");
            vk_gpa_write_record_definite(d->gpa, d->gpa_effects, d->gpa_count);
            return;
        }
    }
    if (trace) rt_log("vk: GPA donor missing exact selected native descriptor");
}'''),
])
edit('runtime/vk_gpa.c',[
('''    if (!coverage->unknown && definite && !definite->invalid &&
        rc_registry_write_complete_gpa_projection(registry, &completion, definite->spans, definite->count) == RC_REGISTRY_OK)
        return;''',
'''    if (!coverage->unknown && definite && !definite->invalid) {
        RcRegistryResult projected =
            rc_registry_write_complete_gpa_projection(registry, &completion, definite->spans, definite->count);
        if (cfg_get("NX2NAVI_PROBE_ORDERED_UBO_MERGE"))
            rt_log("vk: GPA donor completion %llu/%llu native parts %u affected %u uncertain %u status %d",
                   (unsigned long long)scope->position.scene, (unsigned long long)scope->position.ordinal,
                   definite->count, completion.written_count, completion.uncertain_count, (int)projected);
        if (projected == RC_REGISTRY_OK) return;
    } else if (cfg_get("NX2NAVI_PROBE_ORDERED_UBO_MERGE")) {
        rt_log("vk: GPA donor untyped completion %llu/%llu unknown %d native parts %u replaced %d",
               (unsigned long long)scope->position.scene, (unsigned long long)scope->position.ordinal,
               coverage->unknown, definite ? definite->count : 0, definite && definite->invalid);
    }'''),
('''    GpaDefiniteWrite *write = calloc(1, sizeof *write);
    if (!write) return;
    uint64_t primary''','''    GpaDefiniteWrite *write = calloc(1, sizeof *write);
    if (!write) return;
    const int trace = cfg_get("NX2NAVI_PROBE_ORDERED_UBO_MERGE") != NULL;
    unsigned step = 0;
    uint64_t primary'''),
('''        const VkGpaEffectRange range = ranges[i];
        if (!range.size''','''        const VkGpaEffectRange range = ranges[i];
        step = 1;
        if (!range.size'''),
('''        VkMemSpanCapture **hold = &write->holds[write->held];
        if (vk_mem_span_native_input''','''        VkMemSpanCapture **hold = &write->holds[write->held];
        step = 2;
        if (vk_mem_span_native_input'''),
('''        VkBuffer twin_buffer;
        if (!vk_mem_span_gpa_donor''','''        VkBuffer twin_buffer;
        step = 3;
        if (!vk_mem_span_gpa_donor'''),
('''        uint64_t primary_address = vk_gpa_device_address(span.buffer), twin_address = vk_gpa_device_address(twin_buffer);
        if (!primary_address''','''        uint64_t primary_address = vk_gpa_device_address(span.buffer), twin_address = vk_gpa_device_address(twin_buffer);
        step = 4;
        if (!primary_address'''),
('''        free(mapped);
        if (at != end) goto refuse;''','''        free(mapped);
        step = 5;
        if (at != end) goto refuse;'''),
('''    plat_mutex_unlock(&gpa_lock);
    if (current) return;
refuse:
    definite_release(write);''','''    plat_mutex_unlock(&gpa_lock);
    step = 6;
    if (current) {
        if (trace) rt_log("vk: GPA donor retained exact primary/twin projection, %u spans", write->count);
        return;
    }
refuse:
    if (trace) rt_log("vk: GPA donor rejected at step %u, holds %u spans %u", step, write->held, write->count);
    definite_release(write);'''),
])
payload=''.join(patch).encode()
(stage/'provenance.patch').write_bytes(payload)
(stage/'manifest.json').write_text(json.dumps({'base_exe':'7698224159dbb0665e620294abaf9cbd4b261f5053e13002ca323a2ec625e716',
    'base_archive':'07aaf4f6e5aab7a385c2db59afa4d2f2f57e54b2146c6773ced47b7f2d92a490',
    'patch':sha256(payload).hexdigest(), 'files':manifest},indent=2)+'\n')

