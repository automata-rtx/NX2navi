from pathlib import Path
p=Path('build/private-buffer-source/tests/indirect_span_capture_check.py')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('device_end = source.index("\\n}", device) + 2',
    '''device_end = source.index("\\n}", device) + 2
mirror = source.index("static int span_record_mirror_input(",source.index("static void mem_use_locked("))
mirror_end = source.index("\\n}", mirror) + 2''')
one('''    unsigned refs;
    int kind,mstate;''','''    unsigned refs,mirror_input_refs;
    uint32_t acc_sub,vd_use_sub;
    int kind,mstate;''')
one('MS_ON,MS_REFUSED,VK_MCLS_DEVICE','MS_ON,MS_REFUSED,MS_PENDING,VK_MCLS_DEVICE')
one('typedef struct VkMemSpanCapture VkMemSpanCapture;',
    '''typedef struct VkMemSpanCapture VkMemSpanCapture;
typedef struct {void *pool;uint64_t mirror_incarnation;} VkMemInputProvider;''')
one('static int pool_lock, held;',
    '''static int pool_lock,held,use_lock,mirror_syncs;
static uint32_t msub=11;
static int vk_exec_shared(void){return 1;}
static void plat_mutex_lock(int *lock){assert(lock==&use_lock&&!*lock&&!held);*lock=1;}
static void plat_mutex_unlock(int *lock){assert(lock==&use_lock&&*lock&&!held);*lock=0;}
static void mirror_sync(PoolRec *pool){
    assert(use_lock&&held&&pool->mstate==MS_ON&&pool->mirror_input_refs);
    pool->acc_sub=msub;mirror_syncs++;
}''')
one('    void **input_providers;', '    VkMemInputProvider *input_providers;')
one('static void vk_mem_recorded_provider_release(void *p){destroy_rec(NULL,p);}','')
one('    vk_mem_recorded_provider_release(batch.input_providers[0]);',
    '    vk_mem_input_provider_release(batch.input_providers[0]);')
one('''    void *native=vk_mem_span_take_input_provider(&inputs[0]);
    assert(!inputs[0]&&native==&physical&&physical.refs==2&&window.refs==1);
    destroy_rec(NULL,native);''',
    '''    VkMemInputProvider native=vk_mem_span_take_input_provider(&inputs[0]);
    assert(!inputs[0]&&native.pool==&physical&&!native.mirror_incarnation&&physical.refs==2&&window.refs==1);
    vk_mem_input_provider_release(native);''')
one('''    vk_mirror_on=1;
    assert(vk_mem_span_native_input(args,size,1,&exact,&direct)==RC_REGISTRY_UNSUPPORTED);
    assert(!direct&&imported.refs==1);
    vk_mirror_on=0;''','''    vk_mirror_on=1;
    imported.mstate=MS_PENDING;
    assert(vk_mem_span_native_input(args,size,1,&exact,&direct)==RC_REGISTRY_UNSUPPORTED);
    assert(!direct&&imported.refs==1&&!imported.mirror_input_refs);
    imported.mstate=MS_ON;
    assert(vk_mem_span_native_input(args,size,1,&exact,&direct)==RC_REGISTRY_OK);
    assert(exact.buffer==imported.mbuf&&exact.avail==size&&imported.mirror_input_refs==1&&imported.refs==2);
    assert(vk_mem_span_record_input(direct,&exact)&&mirror_syncs==1&&imported.vd_use_sub==msub);
    assert(vk_mem_span_record_input(direct,&exact)&&mirror_syncs==1&&!use_lock);
    VkMemInputProvider mirror_provider=vk_mem_span_take_input_provider(&direct);
    assert(!direct&&mirror_provider.pool==&imported&&mirror_provider.mirror_incarnation==imported.mirror_incarnation);
    assert(imported.mirror_input_refs==1&&imported.refs==2);
    assert(vk_mem_span_native_input(args,size,1,&exact,&direct)==RC_REGISTRY_OK&&imported.mirror_input_refs==2);
    vk_mem_span_capture_release(&direct);
    assert(imported.mirror_input_refs==1&&imported.refs==2);
    vk_mem_input_provider_release(mirror_provider);
    assert(!imported.mirror_input_refs&&imported.refs==1);
    vk_mirror_on=0;''')
one('source[vectors:vectors_end] + "\\n" + source[expected:expected_end] + "\\n" +',
    'source[vectors:vectors_end] + "\\n" + source[expected:expected_end] + "\\n" + source[mirror:mirror_end] + "\\n" +')
p.write_text(s)
