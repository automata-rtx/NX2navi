from pathlib import Path
p=Path('build/private-optional-mirror/tests/indirect_span_capture_check.py')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
s=s.replace("mirror_pending_scene(const PoolRec *pool) {","mirror_import_scene(const PoolRec *pool) {")
one('pending_scene_end = source.index("\\n}", pending_scene) + 2',
'''pending_scene_end = source.index("\\n}", pending_scene) + 2
prepare_mirror = source.index("static int mirror_prepare_input(", source.index("static void mem_use_locked("))
prepare_mirror_end = source.index("\\n}", prepare_mirror) + 2
sync = (ROOT / "runtime/vk_sync.c").read_text()
publish_safe = sync.index("int vk_sync_mirror_publication_safe(")
publish_safe_end = sync.index("\\n}", publish_safe) + 2
exec_source = (ROOT / "runtime/vk_exec.c").read_text()
mirror_policy = exec_source.index("VkMemMirrorInputPolicy vk_exec_mirror_input_policy(")
mirror_policy_end = exec_source.index("\\n}", mirror_policy) + 2''')
one('''    uint32_t acc_sub,vd_use_sub,mirror_checked_sub;
    int kind,mstate;''','''    uint32_t acc_sub,vd_use_sub,mirror_checked_sub;
    uint64_t mirror_import_only_scene;
    int kind,mstate;''')
one('MS_ON,MS_REFUSED,MS_PENDING,VK_MCLS_DEVICE','MS_ON,MS_REFUSED,MS_PENDING,MS_NONE,MS_CREATING,VK_MCLS_DEVICE')
one('typedef struct {void *pool;uint64_t mirror_incarnation;} VkMemInputProvider;',
'''typedef struct {void *pool;uint64_t mirror_incarnation;} VkMemInputProvider;
typedef enum {VK_MEM_MIRROR_EXISTING,VK_MEM_MIRROR_IMPORT,VK_MEM_MIRROR_PREPARE} VkMemMirrorInputPolicy;
static void vk_mem_span_capture_release(VkMemSpanCapture **);''')
one('static int vk_exec_shared(void){return 1;}',
'''static int shared=1;
static int vk_exec_shared(void){return shared;}''')
one('''static int mem_backing_current_range(const MemBackingCapture *c,uint64_t address,uint64_t size) {
    return c && rc_backing_capture_range_current(c->store,c->capture,address,size);
}''',
'''static int mem_backing_current_range(const MemBackingCapture *c,uint64_t address,uint64_t size) {
    return c && rc_backing_capture_range_current(c->store,c->capture,address,size);
}
static int mem_backing_current(const MemBackingCapture *c) {
    return c && rc_backing_capture_current(c->store,c->capture);
}''')
one('static void vk_mem_span_capture_release(VkMemSpanCapture **);',
    'void vk_mem_span_capture_release(VkMemSpanCapture **);')
one('''static int vk_device_is_lost(void){return 0;}''',
'''static int vk_device_is_lost(void){return 0;}
static int progress_stopped(void){return stop;}
static uint64_t recording_scene,cur_fence,ordinary_parts,covered_ordinary_parts,exec_sig,done,issued;
static int npart_cbs,held_n;
static int optional_attempts,optional_installs,optional_ready;
static void mem_use_locked(VkMemSpan *sp) {
    PoolRec *pool=sp->pool;
    assert(!shared&&!held&&pool&&(pool->mstate==MS_NONE||pool->mstate==MS_PENDING));
    optional_attempts++;
    if (optional_ready) {
        pool->mstate=MS_ON;sp->buffer=pool->mbuf;optional_installs++;
    }
}''')
one('''    unsigned recorded;
} VkExec;''','''    int in_pass,recorded;
    uint64_t resource_op,resource_next;
} VkExec;
static VkExec *x_cur;
static struct {uint64_t drained,out;} Q;
static int part_start;''')
one('''    assert(graphics_vertices_select(&ex,&draw)==VK_EXEC_GRAPHICS_READY&&lookups==before+1);''',
'''    assert(graphics_vertices_select(&ex,&draw,VK_MEM_MIRROR_EXISTING)==VK_EXEC_GRAPHICS_READY&&lookups==before+1);''')
s=s.replace('graphics_vertices_select(&ex,&draw)==','graphics_vertices_select(&ex,&draw,VK_MEM_MIRROR_EXISTING)==')
one('''static void vertex_bindings(uint64_t address,''',
'''static void optional_order(void) {
    registry=rc_registry_create((RcRegistryConfig){8,4,4});assert(registry);
    VkExec ex={.fence=8,.resource_next=1,.resource_op=2};
    x_cur=&ex;recording_scene=cur_fence=ex.fence;issued=done=7;shared=0;
    position=(RcRegistryPosition){8,4};
    assert(rc_registry_declare_through(registry,position)==RC_REGISTRY_OK);
    assert(vk_exec_mirror_input_policy(&ex,0)==VK_MEM_MIRROR_EXISTING);
    Q.out=1;
    assert(vk_exec_mirror_input_policy(&ex,1)==VK_MEM_MIRROR_EXISTING);
    Q.drained=1;ex.recorded=1;
    assert(vk_exec_mirror_input_policy(&ex,1)==VK_MEM_MIRROR_IMPORT);
    ex.recorded=part_start=0;
    held_n=1;assert(vk_exec_mirror_input_policy(&ex,1)==VK_MEM_MIRROR_IMPORT);
    held_n=0;npart_cbs=1;assert(vk_exec_mirror_input_policy(&ex,1)==VK_MEM_MIRROR_IMPORT);
    npart_cbs=0;ordinary_parts=1;assert(vk_exec_mirror_input_policy(&ex,1)==VK_MEM_MIRROR_IMPORT);
    covered_ordinary_parts=1;done=6;
    assert(vk_exec_mirror_input_policy(&ex,1)==VK_MEM_MIRROR_IMPORT);
    done=7;exec_sig=8;assert(vk_exec_mirror_input_policy(&ex,1)==VK_MEM_MIRROR_IMPORT);
    exec_sig=7;assert(vk_exec_mirror_input_policy(&ex,1)==VK_MEM_MIRROR_PREPARE);
    position.ordinal=2;assert(vk_exec_mirror_input_policy(&ex,1)==VK_MEM_MIRROR_EXISTING);
    rc_registry_destroy(registry);
    x_cur=NULL;shared=1;
}

static void vertex_bindings(uint64_t address,''')
one('''    protected_cpu_input();
    const uint64_t page''','''    protected_cpu_input();
    optional_order();
    const uint64_t page''')
one('''    vk_mem_input_provider_release(mirror_provider);
    assert(!imported.mirror_input_refs&&imported.refs==1);
    vk_mirror_on=0;''',
'''    vk_mem_input_provider_release(mirror_provider);
    assert(!imported.mirror_input_refs&&imported.refs==1);
    imported.mstate=MS_NONE;shared=0;
    assert(vk_mem_span_prepare_native_input(args,size,1,VK_MEM_MIRROR_IMPORT,&exact,&direct)==RC_REGISTRY_OK);
    assert(exact.buffer==imported.buf&&!optional_attempts&&!optional_installs);
    assert(mirror_import_scene(&imported)&&vk_mem_span_record_input(direct,&exact));
    vk_mem_span_capture_release(&direct);
    assert(vk_mem_span_native_input(args,size,1,&exact,&direct)==RC_REGISTRY_OK&&exact.buffer==imported.buf);
    vk_mem_span_capture_release(&direct);
    ++msub;
    assert(vk_mem_span_prepare_native_input(args,size,1,VK_MEM_MIRROR_PREPARE,&exact,&direct)==RC_REGISTRY_OK);
    assert(exact.buffer==imported.buf&&optional_attempts==1&&!optional_installs&&mirror_import_scene(&imported));
    vk_mem_span_capture_release(&direct);
    ++msub;optional_ready=1;
    assert(vk_mem_span_prepare_native_input(args,size,1,VK_MEM_MIRROR_PREPARE,&exact,&direct)==RC_REGISTRY_OK);
    assert(exact.buffer==imported.mbuf&&optional_attempts==2&&optional_installs==1&&imported.mirror_input_refs==1);
    vk_mem_span_capture_release(&direct);
    shared=1;vk_mirror_on=0;''')
one('''source[pending_scene:pending_scene_end] + "\\n" + source[mirror:mirror_end] + "\\n" +''',
'''source[pending_scene:pending_scene_end] + "\\n" + source[mirror:mirror_end] + "\\n" +
                 source[prepare_mirror:prepare_mirror_end] + "\\n" +
                 sync[publish_safe:publish_safe_end] + "\\n" +''')
one('''draw_prefix + draw[vertices:vertex_bind_end] + draw_types + draw[provider:provider_end] + "\\n" +''',
'''draw_prefix + exec_source[mirror_policy:mirror_policy_end] + "\\n" +
                 draw[vertices:vertex_bind_end] + draw_types + draw[provider:provider_end] + "\\n" +''')
p.write_text(s)
