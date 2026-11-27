from pathlib import Path
p=Path('build/private-storage-spans/runtime/vk_exec_draw.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
marker='static void effect_emit(void *context,uint64_t addr,uint64_t size,RcRegistryWriterKind kind) {'
one(marker,'''static void effect_declare_storage_output(EffectDeclaration *declaration, const EffectStorageCapture *storage,
                                          uint64_t address, uint64_t size) {
    RcSourceRange whole = {1, storage->addr, storage->authority_size};
    if (size) resource_effects_add(declaration->commands, (RcSourceRange){1, address, size}, whole, RC_REGISTRY_BUFFER);
    else resource_effects_empty(declaration->commands, whole);
    effect_declare_storage_host(declaration, storage, address, size);
}

'''+marker)
one('''    int whole=0;
    for(size_t i=0;i<n;i++)whole|=ranges[i].kind==RC_EFFECT_SSBO_WHOLE;''',
    '''    int unknown_envelope = 0;
    for (size_t i = 0; i < n; i++) {
        if (ranges[i].kind != RC_EFFECT_SSBO_WHOLE) continue;
        const EffectStorageCapture *storage = effect_storage_find(c, ranges[i].set, ranges[i].binding);
        unknown_envelope |= !storage || !storage->mapped_count;
    }''')
one('''            resource_effects_empty(d->commands,(RcSourceRange){1,v->addr,v->authority_size});
            effect_declare_storage_host(d, v, 0, 0);''','''            effect_declare_storage_output(d, v, 0, 0);''')
one('''                resource_effects_add(d->commands,(RcSourceRange){1,v->addr+r->begin,r->size},
                    (RcSourceRange){1,v->addr,v->authority_size},RC_REGISTRY_BUFFER);
                effect_declare_storage_host(d, v, v->addr + r->begin, r->size);''',
    '''                effect_declare_storage_output(d, v, v->addr + r->begin, r->size);''')
one('''        if(whole){resource_effects_opaque(d->commands);effect_stats.opaque_stages++;}''',
    '''        if (unknown_envelope) { resource_effects_opaque(d->commands); effect_stats.opaque_stages++; }''')
one('''                resource_effects_add(d->commands, (RcSourceRange){1,v->addr,v->authority_size},
                                     (RcSourceRange){1,v->addr,v->authority_size},RC_REGISTRY_BUFFER);
                effect_declare_storage_host(d, v, v->addr, v->authority_size);''',
    '''                effect_declare_storage_output(d, v, v->addr, v->authority_size);''')
p.write_text(s)
