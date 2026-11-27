from pathlib import Path
p=Path('build/private-storage-spans/runtime/vk_exec_draw.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('''    int vertices_known,direct_dispatch,read_proof_active;''',
    '''    int vertices_known,direct_dispatch,read_proof_active,native_bindings;''')
one('''    int gpa_unknown,gpa_declared,gpa_prepared,gpa_recorded;''',
    '''    int gpa_unknown,gpa_declared,gpa_prepared,gpa_recorded,native_bindings;''')
marker='static EffectStorageCapture *effect_storage_bind(EffectInputCapture *c,const GfxShaderRes *r) {'
one(marker,'''static const p_bind_buf *effect_storage_fixed(const VkExec *ex, int stage, const GfxShaderRes *resource) {
    if (resource->ptr || resource->cbuf_slot != 0 || resource->count > 1) return NULL;
    int uniform;
    int slot = ssbo_slot(resource, stage, &uniform);
    if (slot < 0 || slot >= 16 || uniform) return NULL;
    const p_bind_buf *binding = &ex->ssbo[stage][slot];
    return binding->addr && binding->size ? binding : NULL;
}

static EffectStorageCapture *effect_storage_new(EffectInputCapture *capture) {
    if (capture->storage_count == capture->storage_capacity) {
        uint32_t capacity = capture->storage_capacity ? 2 * capture->storage_capacity : 8;
        void *next = realloc(capture->storage, (size_t)capacity * sizeof *capture->storage);
        if (!next) return NULL;
        capture->storage = next;
        capture->storage_capacity = capacity;
    }
    return &capture->storage[capture->storage_count++];
}

static EffectStorageCapture *effect_storage_native(EffectInputCapture *capture, const GfxShaderRes *resource) {
    const p_bind_buf *binding = effect_storage_fixed(capture->ex, capture->stage, resource);
    if (!binding) return NULL;
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();
    uint64_t lead = vk_caps.sbuf_align ? binding->addr & (vk_caps.sbuf_align - 1) : 0;
    uint64_t address = binding->addr - lead;
    if (!address || binding->size > UINT64_MAX - lead) return NULL;
    uint64_t limit = binding->size + lead;
    if (limit > LIM.sbo_max) limit = LIM.sbo_max;
    if (!limit) return NULL;
    int written = !!(resource->flags & 1);
    uint64_t alignment = written ? vk_caps.storage_write_alignment : 1;
    if (!alignment || (alignment & (alignment - 1)) || limit > UINT64_MAX - (alignment - 1)) return NULL;
    uint64_t aperture = (limit + alignment - 1) & ~(alignment - 1);
    VkMemSpan selected;
    VkMemSpanCapture *native = NULL;
    if (vk_mem_span_native_input(address, aperture, 1, &selected, &native) != RC_REGISTRY_OK) return NULL;
    uint64_t size = limit < selected.avail ? limit : selected.avail;
    uint64_t authority = (size + alignment - 1) & ~(alignment - 1);
    RcInterval *mapped = NULL;
    uint32_t count = size && selected.offset % LIM.sbo_align == 0 && selected.offset % alignment == 0 &&
        authority <= selected.avail ? vk_mem_span_input_intervals(native, address, authority, &mapped) : 0;
    EffectStorageCapture *out = count ? effect_storage_new(capture) : NULL;
    if (!out) {
        free(mapped);
        vk_mem_span_capture_release(&native);
        return NULL;
    }
    *out = (EffectStorageCapture){.set = resource->set, .binding = resource->binding, .addr = address, .size = size,
        .authority_size = authority, .descriptor = {selected.buffer, selected.offset, size}, .span = selected,
        .resource = resource, .native = native, .mapped = mapped, .mapped_count = count, .written = written,
        .visible = vk_mem_span_input_cpu_visible(native)};
    capture->native_storage++;
    return out;
}

'''+marker)
one('''    if(r->cbuf_slot==VK_GPA_CB_SLOT || r->count>1 ||
       (r->cbuf_slot>=MESHFB_CB_TASK && r->cbuf_slot<=MESHFB_CB_LIST)) return NULL;
    if(!__atomic_load_n(&LIM.ubo_max,__ATOMIC_ACQUIRE)) limits_init();''',
    '''    if(r->cbuf_slot==VK_GPA_CB_SLOT || r->count>1 ||
       (r->cbuf_slot>=MESHFB_CB_TASK && r->cbuf_slot<=MESHFB_CB_LIST)) return NULL;
    if (c->native_bindings) {
        EffectStorageCapture *native = effect_storage_native(c, r);
        if (native) return native;
    }
    if(!__atomic_load_n(&LIM.ubo_max,__ATOMIC_ACQUIRE)) limits_init();''')
one('''    if(c->storage_count==c->storage_capacity) {
        uint32_t cap=c->storage_capacity?c->storage_capacity*2:8;
        void *p=realloc(c->storage,(size_t)cap*sizeof *c->storage);
        if(!p) return NULL;c->storage=p;c->storage_capacity=cap;
    }
    // Match bind_range: mirror selection may replace the imported buffer. Capture the selected GPU backing,
    // not the pre-selection guest import, so narrowed inputs/writers execute against the same storage as normal binds.
    VK_MEM_USE(sp);
    EffectStorageCapture *v=&c->storage[c->storage_count++];''',
    '''    EffectStorageCapture *v = effect_storage_new(c);
    if (!v) return NULL;
    VK_MEM_USE(sp);''')
one('''static EffectInputCapture *effect_active_capture(VkExec *ex,int st) {
    EffectDeclaration *d=effect_current;
    if(!d || st<0 || st>=8 || ex->prog!=d->program || !ex->prog ||
       ex->prog->serial!=d->program_serial || ex->dc->mo_ovr_on || ex->dc->sf_mvprev) return NULL;
    EffectInputCapture *c=d->capture[st];return c && c->narrowed?c:NULL;
}''',
    '''static EffectInputCapture *effect_scope_capture(VkExec *ex, int stage) {
    EffectDeclaration *d = effect_current;
    if (!d || stage < 0 || stage >= 8 || ex->prog != d->program || !ex->prog ||
        ex->prog->serial != d->program_serial || ex->dc->mo_ovr_on || ex->dc->sf_mvprev) return NULL;
    return d->capture[stage];
}

static EffectInputCapture *effect_active_capture(VkExec *ex,int st) {
    EffectInputCapture *capture = effect_scope_capture(ex, st);
    return capture && capture->narrowed ? capture : NULL;
}''')
old='''static int effect_storage_descriptor(VkExec *ex,int st,const GfxShaderRes *r,int written,VkDescriptorBufferInfo *out) {
    EffectInputCapture *c=effect_active_capture(ex,st);
    EffectStorageCapture *v=c?effect_storage_find(c,r->set,r->binding):NULL;
    if(!v) return 0;
    *out=v->descriptor;
    if(written) {
        note_written(ex,v->addr,v->authority_size,&v->span);
        vk_mem_gpu_wrote_shader(&v->span,v->authority_size);vk_usnap_drop(v->addr,v->authority_size);
    }
    return 1;
}'''
new='''static int effect_storage_descriptor(VkExec *ex,int st,const GfxShaderRes *r,int written,VkDescriptorBufferInfo *out) {
    EffectInputCapture *c = effect_scope_capture(ex, st);
    EffectStorageCapture *v = c ? effect_storage_find(c, r->set, r->binding) : NULL;
    if (!v) return 0;
    int exact = v->mapped_count && c->native_bindings;
    if (!exact && !c->narrowed) return 0;
    if (exact) {
        if (v->resource != r || v->written != !!written ||
            rc_registry_position_compare(c->read_position, vk_exec_resource_position()) ||
            (!v->recorded && !vk_mem_span_record_input(v->native, &v->span))) {
            vk_exec_required_graphics_unavailable(ex, effect_current->opcode, "retained storage buffer input changed");
            *out = (VkDescriptorBufferInfo){0};
            return 1;
        }
        if (!v->recorded) {
            vk_exec_record_native_input_provider(ex, &v->native);
            v->recorded = 1;
        }
        *out = c->narrowed ? v->descriptor : (VkDescriptorBufferInfo){v->span.buffer, v->span.offset, v->size};
    } else {
        *out = v->descriptor;
    }
    if (written) {
        if (exact) note_buffer_written(ex, v->addr, v->authority_size, &v->span, v->visible, v->mapped, v->mapped_count);
        else note_written(ex, v->addr, v->authority_size, &v->span);
        vk_mem_gpu_wrote_shader(&v->span, v->authority_size);
        vk_usnap_drop(v->addr, v->authority_size);
    }
    return 1;
}'''
one(old,new)
one('''    for(int st=0;st<8;st++) exact_inputs |= effect_active_capture(ex,st)!=NULL;''',
    '''    for (int st = 0; st < 8; st++) {
        const EffectInputCapture *capture = effect_scope_capture(ex, st);
        exact_inputs |= capture && (capture->narrowed || (capture->native_bindings && capture->native_storage));
    }''')
# Stop before preparation of downstream image writes on a refused exact storage input.
one('''    if (!prepare_storage_images(ex, info)) {
        binding_manifest_cancel(ex);''',
    '''    if (vk_exec_recording_failed() || !prepare_storage_images(ex, info)) {
        binding_manifest_cancel(ex);''')
one('''    d->opcode=opcode;
    d->images=receipt->images;''',
    '''    d->opcode=opcode;
    d->native_bindings=1;
    d->images=receipt->images;''')
one('''    d->opcode=opcode;
    // Front preparation can be nested''',
    '''    d->opcode=opcode;
    d->native_bindings=graphics && graphics_current && !graphics_current->compatibility && !graphics_current->fallback;
    // Front preparation can be nested''')
one('''    for(int st=0;st<8;st++)if(d->capture[st]) {free(d->capture[st]->storage);free(d->capture[st]);}''',
    '''    for (int st = 0; st < 8; st++) {
        EffectInputCapture *capture = d->capture[st];
        if (!capture) continue;
        for (uint32_t i = 0; i < capture->storage_count; i++) {
            EffectStorageCapture *storage = &capture->storage[i];
            vk_mem_span_capture_release(&storage->native);
            free(storage->mapped);
        }
        free(capture->storage);
        free(capture);
    }''')
p.write_text(s)
