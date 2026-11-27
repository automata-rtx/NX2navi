from pathlib import Path
p=Path('build/private-storage-spans/runtime/vk_exec_draw.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
marker='static void effect_emit(void *context,uint64_t addr,uint64_t size,RcRegistryWriterKind kind) {'
one(marker,'''static void effect_declare_storage_host(EffectDeclaration *declaration, const EffectStorageCapture *storage,
                                        uint64_t address, uint64_t size) {
    if (!storage->mapped_count) {
        effect_declare_host(declaration, &storage->span, storage->addr, storage->authority_size,
                            address, size, RC_REGISTRY_BUFFER);
        return;
    }
    RcInterval *written = NULL;
    uint32_t count = size ? resource_host_interval_slice(storage->mapped, storage->mapped_count,
                                                         address, size, &written) : 0;
    if (((size && !count) || resource_effects_add_intervals(declaration->commands, written, count,
                                                            storage->mapped, storage->mapped_count,
                                                            RC_REGISTRY_BUFFER) != RC_REGISTRY_OK) &&
        resource_effects_opaque_intervals(declaration->commands, NULL) != RC_REGISTRY_OK)
        rc_registry_fail_closed(rc_registry_runtime());
    free(written);
}

'''+marker)
one('''    if(!write_class){effect_stats.readonly_stages++;return;}
    const GfxShaderRes *rs;int nr=gfx_shader_resources(shader,GFX_RES_SSBO,&rs);
    int writes=0,gpa=0;
    for(int i=0;i<nr;i++) if(rs[i].flags&1) {writes++;gpa|=rs[i].cbuf_slot==VK_GPA_CB_SLOT;}
    if(!writes)return;''',
    '''    if (!write_class) effect_stats.readonly_stages++;
    const GfxShaderRes *rs;
    int nr = gfx_shader_resources(shader, GFX_RES_SSBO, &rs);
    int writes = 0, gpa = 0, fixed_reads = 0;
    for (int i = 0; i < nr; i++) {
        if ((rs[i].flags & 1) && write_class) {
            writes++;
            gpa |= rs[i].cbuf_slot == VK_GPA_CB_SLOT;
        } else if (!(rs[i].flags & 1) && d->native_bindings && effect_storage_fixed(ex, st, &rs[i])) {
            fixed_reads++;
        }
    }
    if (!writes && !fixed_reads) return;''')
one('''    *c=(EffectInputCapture){.ex=ex,.shader=shader,.stage=st,
        .read_position={d->position.scene,d->position.ordinal-1}};
    d->capture[st]=c;
    int direct=op==OP_DISPATCH;c->direct_dispatch=direct;''',
    '''    *c=(EffectInputCapture){.ex=ex,.shader=shader,.stage=st,.native_bindings=d->native_bindings,
        .read_position={d->position.scene,d->position.ordinal-1}};
    d->capture[st]=c;
    if (fixed_reads) {
        for (int i = 0; i < nr; i++)
            if (!(rs[i].flags & 1) && !effect_storage_find(c, rs[i].set, rs[i].binding))
                effect_storage_native(c, &rs[i]);
    }
    if (!writes) return;
    int direct=op==OP_DISPATCH;c->direct_dispatch=direct;''')
one('''            effect_declare_host(d, &v->span, v->addr, v->authority_size, 0, 0, RC_REGISTRY_BUFFER);''',
    '''            effect_declare_storage_host(d, v, 0, 0);''')
one('''                effect_declare_host(d, &v->span, v->addr, v->authority_size, v->addr + r->begin, r->size,
                                    RC_REGISTRY_BUFFER);''',
    '''                effect_declare_storage_host(d, v, v->addr + r->begin, r->size);''')
one('''            if(v && !rs[i].ptr && !ubo_ptr_res(&rs[i]))effect_emit(d,v->addr,v->size,RC_REGISTRY_BUFFER);
            else effect_emit(d,0,UINT64_MAX,RC_REGISTRY_BUFFER);''',
    '''            if (v && v->mapped_count) {
                // Robust storage bounds were captured with this exact descriptor. Enumerate that envelope
                // even when shader evaluation couldn't distinguish a smaller output footprint.
                resource_effects_add(d->commands, (RcSourceRange){1,v->addr,v->authority_size},
                                     (RcSourceRange){1,v->addr,v->authority_size},RC_REGISTRY_BUFFER);
                effect_declare_storage_host(d, v, v->addr, v->authority_size);
            } else if(v && !rs[i].ptr && !ubo_ptr_res(&rs[i]))effect_emit(d,v->addr,v->size,RC_REGISTRY_BUFFER);
            else effect_emit(d,0,UINT64_MAX,RC_REGISTRY_BUFFER);''')
one('''    for(int st=0;st<8;st++){d->shader[st]=NULL;if(d->capture[st])d->capture[st]->narrowed=0;}''',
    '''    for (int st = 0; st < 8; st++) {
        d->shader[st] = NULL;
        if (d->capture[st]) d->capture[st]->narrowed = d->capture[st]->native_bindings = 0;
    }''')
one('''            if(v->immutable && !effect_command_input_clear(d,v->addr,v->descriptor.range))compatible=0;''',
    '''            if (!v->immutable) continue;
            if (!effect_command_input_clear(d,v->addr,v->descriptor.range)) compatible = 0;
            uint64_t size = v->descriptor.range;
            for (uint32_t j = 0; j < v->mapped_count && size; j++) {
                RcSourceRange range = v->mapped[j].range;
                if (range.size > size) range.size = size;
                size -= range.size;
                if (!resource_effects_read_allowed_range(d->commands, range)) compatible = 0;
            }''')
p.write_text(s)
