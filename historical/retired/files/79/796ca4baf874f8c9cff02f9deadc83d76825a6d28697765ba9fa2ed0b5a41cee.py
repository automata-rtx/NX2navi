from pathlib import Path
d = Path('build/private-optional-mirror/tests')
p=d/'indirect_span_capture_check.py'
s=p.read_text()
a='''static void mem_use_locked(VkMemSpan *sp) {
    PoolRec *pool=sp->pool;
    assert(!shared&&!held&&pool&&(pool->mstate==MS_NONE||pool->mstate==MS_PENDING));
    optional_attempts++;
    if (optional_ready) {
        pool->mstate=MS_ON;sp->buffer=pool->mbuf;optional_installs++;
    }
}'''
b='''static void mirror_attempt_locked(PoolRec *pool,int verify_import) {
    assert(verify_import&&!shared&&!held&&pool&&(pool->mstate==MS_NONE||pool->mstate==MS_PENDING));
    optional_attempts++;
    if (optional_ready) {
        pool->mstate=MS_ON;optional_installs++;
    }
}'''
assert s.count(a)==1
p.write_text(s.replace(a,b))
p=d/'mirror_preparation_progress_check.py'
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one("dependency = re.search(r'typedef struct \{[^}]*\} RcVmaDependency;', vma, re.S)[0]",
    "dependency = re.search(r'typedef struct RcVmaDependency \{[^}]*\} RcVmaDependency;', vma, re.S)[0]")
one('''    _Atomic uint32_t mirror_checked_sub;
    RcVmaDependency mirror_dependency;''','''    _Atomic uint32_t mirror_checked_sub;
    _Atomic uint64_t mirror_import_only_scene;
    uint64_t mirror_incarnation;
    void *host_backing;
    RcVmaDependency mirror_dependency;''')
one('''    uint8_t refused_why,twin;''','''    uint8_t refused_why,twin,gpa_host_coherent;''')
one('''static unsigned attempts,destructions,copies,remaps,observations,import_selected;''',
    '''static unsigned attempts,destructions,copies,remaps,observations,import_selected;
static int host_mapping_current=1,host_held,lose_host_during_create;''')
one('''static int vk_device_is_lost(void){return lost;}''',
    '''static int vk_device_is_lost(void){return lost;}
static int mem_backing_read_hold(void *mapping){
    assert(mapping&&pool_lock&&!host_held);
    if (!host_mapping_current) return 0;
    host_held=1;return 1;
}
static void mem_read_release(void){assert(pool_lock&&host_held);host_held=0;}''')
one('''    *out=17;*alloc=19;*status=RC_ADMISSION_OK;
    if(replace_during_create){''','''    *out=17;*alloc=19;*status=RC_ADMISSION_OK;
    if(lose_host_during_create)host_mapping_current=0;
    if(replace_during_create){''')
one('''.import_lo=4096,.import_hi=8192,.gpa_rec=1};}''','''.import_lo=4096,.import_hi=8192,.gpa_rec=1,.gpa_host_coherent=1};}''')
one('''    assert(copies==1&&remaps==1&&nm==1);

    replace_during_create=0;native_result=VK_ERROR_DEVICE_LOST;msub++;''',
    '''    assert(copies==1&&remaps==1&&nm==1);

    replace_during_create=0;
    PoolRec unmapped=make_pool();
    unmapped.host_backing=&unmapped;
    select_pool(&unmapped);
    lose_host_during_create=1;msub++;
    mirror_attempt_locked(&unmapped,1);
    assert(attempts==4&&destructions==2&&unmapped.mstate==MS_REFUSED&&!unmapped.mbuf&&!host_held);
    assert(copies==1&&remaps==1&&nm==1);
    lose_host_during_create=0;host_mapping_current=1;
    PoolRec exact=make_pool();
    exact.host_backing=&exact;
    select_pool(&exact);
    mirror_attempt_locked(&exact,1);
    assert(attempts==5&&copies==2&&remaps==2&&nm==2&&exact.mstate==MS_ON&&!host_held);
    select_pool(&fresh);
    native_result=VK_ERROR_DEVICE_LOST;msub++;''')
one('''    demand(&after,1);assert(attempts==4&&!after.mbuf&&!mirror_pressure_first);''',
    '''    demand(&after,1);assert(attempts==6&&!after.mbuf&&!mirror_pressure_first);''')
one("             'mirror_finish_backing', 'mirror_create_backing', 'mirror_create', 'mirror_retry_due', 'mem_use_locked')",
    """             'mirror_finish_backing', 'mirror_create_backing', 'mirror_create', 'mirror_retry_due',
             'mirror_import_scene', 'mirror_attempt_locked', 'mem_use_locked')""")
p.write_text(s)
