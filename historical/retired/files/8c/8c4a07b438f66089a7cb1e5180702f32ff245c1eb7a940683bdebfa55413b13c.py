from pathlib import Path
p=Path('build/private-buffer-source/tests/indirect_span_capture_check.py')
s=p.read_text()
def one(old,new):
    global s
    assert s.count(old)==1, (old,s.count(old))
    s=s.replace(old,new)
one('    volatile int32_t used;','    volatile int32_t used;\n    int stouched;')
one('enum { POOL_IMPORT,POOL_PHYS,POOL_VIRT,MS_ON,VK_MCLS_DEVICE,VK_MCLS_HOST_CACHED,VK_MCLS_HOST_UNC };',
    'enum { POOL_IMPORT,POOL_PHYS,POOL_VIRT,MS_ON,MS_REFUSED,VK_MCLS_DEVICE,VK_MCLS_HOST_CACHED,VK_MCLS_HOST_UNC };\nstatic int vk_mirror_on;')
one('static VkCtx *vk_ctx(void){return NULL;}',
    'static VkCtx *vk_ctx(void){return NULL;}\nstatic void shadow_touch(PoolRec *r){assert(held&&r->smap);r->stouched++;}\nstatic int vk_mem_lookup(uint64_t address, uint64_t size, VkMemSpan *span);')
one('cases = r"""','''lookup = r"""
static int lookups;
static int vk_mem_lookup(uint64_t address, uint64_t size, VkMemSpan *span) {
    lookups++;
    *span=(VkMemSpan){0};
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *entry=pidx_find(&pool_index,address,size);
    PoolRec *pool=entry?entry->buf:NULL;
    int valid=0;
    if(pool && pool->kind==POOL_IMPORT) {
        *span=(VkMemSpan){.buffer=pool->buf,.offset=address-pool->import_lo,.avail=pool->size-(address-pool->lo),
                          .cls=VK_MCLS_HOST_CACHED,.pool=pool};
        valid=1;
    } else if(pool) valid=pool_device_span(pool,address,size,span,NULL);
    plat_mutex_unlock_shared(&pool_lock);
    return valid;
}
"""
cases = r"""''')
one('    rc_registry_destroy(registry);\n}\nint main(void) {',
'''    rc_registry_destroy(registry);
}
int main(void) {''')
one('    assert(rc_backing_map_close(pool_backings,window.map)==RC_BACKING_OK);\n\n    PoolRec imported=',
'''    // Claim more vertex/index selections than the backing capture table could own at once.
    VkMemSpanCapture *inputs[24]={0};
    VkMemSpan exact={0};
    for(int i=0;i<24;i++)
        assert(vk_mem_span_native_input(args,size,0,&exact,&inputs[i])==RC_REGISTRY_OK);
    assert(physical.refs==25&&window.refs==25&&exact.avail==size);
    for(int i=1;i<24;i++)vk_mem_span_capture_release(&inputs[i]);
    assert(rc_backing_map_replace(pool_backings,window.map,address+2*page,page,physical.backing,page*3)==RC_BACKING_OK);
    assert(vk_mem_span_record_input(inputs[0],&exact));
    assert(lookups==24); // Exact record path never resolves guest VA again.
    void *native=vk_mem_span_take_input_provider(&inputs[0]);
    assert(!inputs[0]&&native==&physical&&physical.refs==2&&window.refs==1);
    assert(rc_backing_map_close(pool_backings,window.map)==RC_BACKING_OK);
    assert(physical.refs==2); // Native lifetime held after virtual window teardown.
    destroy_rec(NULL,native);
    assert(physical.refs==1);

    PoolRec imported=''')
one('    imported.host_backing=&owner;pool_index.buf=&imported;',
'''    imported.host_backing=&owner;pool_index.buf=&imported;
    VkMemSpanCapture *direct=NULL;
    vk_mirror_on=1;
    assert(vk_mem_span_native_input(args,size,1,&exact,&direct)==RC_REGISTRY_UNSUPPORTED);
    assert(!direct&&imported.refs==1);
    vk_mirror_on=0;
    assert(vk_mem_span_native_input(args,size,1,&exact,&direct)==RC_REGISTRY_OK);
    assert(exact.buffer==imported.buf&&exact.avail==size);
    imported.smap=&imported;
    assert(vk_mem_span_record_input(direct,&exact)&&imported.stouched==1);
    vk_mirror_on=1;
    assert(!vk_mem_span_record_input(direct,&exact)); // Current importer is no longer direct eligible.
    vk_mirror_on=0;
    vk_mem_span_capture_release(&direct);''')
one('host_write[slice_start:slice_end] + "\\n" + source[protected:protected_end] + cases',
    'host_write[slice_start:slice_end] + "\\n" + source[protected:protected_end] + lookup + cases')
p.write_text(s)
