from pathlib import Path
p=Path('build/private-buffer-source/tests/indirect_span_capture_check.py')
s=p.read_text()
def one(old,new):
    global s
    assert s.count(old)==1, (old,s.count(old))
    s=s.replace(old,new)
one('slice_end = host_write.index("\\n}", slice_start) + 2',
'''slice_end = host_write.index("\\n}", slice_start) + 2
draw = (ROOT / "runtime/vk_exec_draw.c").read_text()
vertices = draw.index("typedef struct {\\n    NVNbufferRange input;")
vertex_bind_end = draw.index("// NX2NAVI_FOLIAGE_SHADOW_CULL", vertices)
provider = draw.index("static void graphics_record_input_provider(")
provider_end = draw.index("\\n}", provider) + 2
vertex_helpers = draw.index("static uint32_t graphics_vertex_stream_mask(")
vertex_helpers_end = draw.index("typedef struct {\\n    VkExec *ex;\\n    int stage, present;", vertex_helpers)''')
one('cases = r"""', '''draw_prefix = r"""
#define VK_PIPE_ZERO_BINDING 16
#define ZERO_BYTES 16
#define RT_TRACE_PERF 1
#define VK_MUSE_VB 0
typedef struct {uint64_t address,size;} NVNbufferRange;
typedef struct {uint32_t fmt:8,offset:19,stream:5;} va_st;
typedef struct {uint32_t stride,divisor;} TestStream;
typedef struct {uint32_t vattr[16];TestStream vstream[16];} VkPipeState;
typedef struct {uint32_t vs_inputs;} VkPipeInfo;
typedef struct {
    VkBuffer vb[17];
    VkDeviceSize vo[17],vsz[17],vstr[17];
    int vcls[17];
    void *vpool[17];
    NVNbufferRange vin[16];
    uint64_t vgen;
    uint32_t vlegacy;
    int vb_valid;
} CbState;
typedef struct {CbState B;} DrawCtx;
typedef struct {
    void **input_providers;
    int ninput_providers,cinput_providers;
} CbRes;
typedef struct {
    VkCommandBuffer cb;
    DrawCtx *dc;
    VkPipeState pipe;
    NVNbufferRange vbuf[16];
    unsigned recorded;
} VkExec;
typedef enum {
    VK_EXEC_GRAPHICS_READY, VK_EXEC_GRAPHICS_UNAVAILABLE, VK_EXEC_GRAPHICS_INVALIDATED,
} VkExecGraphicsResult;
static struct {VkBuffer zbuf;} Z;
static CbRes batch;
static uint64_t gen=12;
static int rt_trace,fail,raw_resolves,raw_uses;
static VkBuffer last_buffers[17];
static VkDeviceSize last_sizes[17];
static CbRes *cb_res(VkExec *ex){assert(ex);return &batch;}
static void *grow(void *base,int *capacity,size_t bytes) {
    *capacity=*capacity?2**capacity:4;
    void *p=realloc(base,(size_t)*capacity*bytes);
    assert(p);return p;
}
static void vk_mem_recorded_provider_release(void *p){destroy_rec(NULL,p);}
static void vk_exec_required_graphics_unavailable(VkExec *ex,uint32_t opcode,const char *reason) {
    assert(ex&&opcode&&reason);fail++;
}
static VkFormat vk_vertex_format(int fmt,int *type){
    assert(!type);return fmt==1?VK_FORMAT_R32_SFLOAT:VK_FORMAT_UNDEFINED;
}
static uint64_t vk_mem_gen(void){return gen;}
static int vk_mem_resolve(uint64_t address,uint64_t size,VkMemSpan *span){
    raw_resolves++;return vk_mem_lookup(address,size,span);
}
static void mem_use(VkMemSpan *span) {
    raw_uses++;
    PoolRec *pool=span->pool;
    if(vk_mirror_on&&pool&&pool->mstate==MS_ON)span->buffer=pool->mbuf;
}
#define VK_MEM_USE(span) mem_use(&(span))
static void vk_mem_count(int cls,int use,uint64_t size){assert(cls&&use==VK_MUSE_VB&&size);}
static void vk_mem_bound_note(void *pool){assert(pool);}
static int vk_pipeline_vertex_input_dynamic(void){return 1;}
#define vkCmdBindVertexBuffers2 record_vertex_binding
static void record_vertex_binding(VkCommandBuffer cb,uint32_t first,uint32_t count,const VkBuffer *buffers,
                                  const VkDeviceSize *offsets,const VkDeviceSize *sizes,const VkDeviceSize *strides){
    assert(!cb&&!first&&count==17&&offsets&&!strides);
    memcpy(last_buffers,buffers,sizeof last_buffers);
    memcpy(last_sizes,sizes,sizeof last_sizes);
}
"""
draw_types = r"""
typedef struct {
    unsigned opcode;
    int mesh;
    VkPipeState state;
    struct {const VkPipeInfo *info;} use;
    GraphicsVertices vertices;
} VkExecGraphicsDraw;
"""
cases = r"""''')
one('int main(void) {\n    protected_cpu_input();',
'''static void vertex_bindings(uint64_t address, uint64_t page, PoolRec *window, PoolRec *physical) {
    VkPipeInfo info={.vs_inputs=7}; // 2 used usable attrs share slot 2, 1 fixed input has no usable format.
    DrawCtx context={0};
    VkExec ex={.dc=&context};
    va_st a={.fmt=1,.stream=2};
    memcpy(&ex.pipe.vattr[0],&a,sizeof a);
    memcpy(&ex.pipe.vattr[1],&a,sizeof a);
    a=(va_st){.fmt=2,.stream=3};
    memcpy(&ex.pipe.vattr[2],&a,sizeof a);
    ex.vbuf[2]=(NVNbufferRange){address+page-4,12};
    ex.vbuf[3]=(NVNbufferRange){address+page,64};
    Z.zbuf=(VkBuffer)(uintptr_t)9;
    VkExecGraphicsDraw draw={.opcode=1,.state=ex.pipe,.use={&info}};
    int before=lookups;
    assert(graphics_vertices_select(&ex,&draw)==VK_EXEC_GRAPHICS_READY&&lookups==before+1);
    assert(draw.vertices.used==(1u<<2)&&draw.vertices.exact==(1u<<2));
    assert(graphics_vertices_current(&ex,&draw));
    assert(physical->refs==2&&window->refs==2);
    // A remap with identical native numbers must invalidate the capture before output.
    assert(rc_backing_map_replace(pool_backings,window->map,address+page,page,physical->backing,page)==RC_BACKING_OK);
    assert(!graphics_vertices_current(&ex,&draw)&&!graphics_vertices_record(&ex,&draw)&&fail==1);
    assert(!batch.ninput_providers&&!ex.recorded);
    vk_exec_graphics_vertices_release(&draw.vertices);
    assert(physical->refs==1&&window->refs==1);
    assert(graphics_vertices_select(&ex,&draw)==VK_EXEC_GRAPHICS_READY&&graphics_vertices_current(&ex,&draw));
    assert(graphics_vertices_record(&ex,&draw)&&batch.ninput_providers==1);
    assert(physical->refs==2&&window->refs==1);
    ++gen;pool_index.buf=NULL; // Legacy re-resolution would now yield no provider and bind zeros.
    bind_vertex_buffers(&ex,&draw.vertices);
    assert(!raw_resolves&&!raw_uses&&ex.recorded==1);
    assert(last_buffers[2]==physical->buf&&last_sizes[2]==12&&last_buffers[3]==Z.zbuf);
    pool_index.buf=window;
    vk_exec_graphics_vertices_release(&draw.vertices);
    assert(graphics_vertices_select(&ex,&draw)==VK_EXEC_GRAPHICS_READY&&graphics_vertices_record(&ex,&draw));
    bind_vertex_buffers(&ex,&draw.vertices);
    assert(!raw_resolves&&!raw_uses&&ex.recorded==1);
    assert(batch.ninput_providers==1&&physical->refs==2); // Actual batch holds one native owner.
    vk_exec_graphics_vertices_release(&draw.vertices);
    // The following compatibility draw cannot read exact or unused slots from its old raw memo.
    bind_vertex_buffers(&ex,NULL);
    assert(raw_resolves==2&&raw_uses==2&&last_buffers[3]==physical->buf&&ex.recorded==2);
    bind_vertex_buffers(&ex,NULL);
    assert(raw_resolves==2&&raw_uses==2&&ex.recorded==2);
    vk_mem_recorded_provider_release(batch.input_providers[0]);
    free(batch.input_providers);
    batch=(CbRes){0};
    assert(physical->refs==1&&window->refs==1);
}

int main(void) {
    protected_cpu_input();''')
one('    assert(lookups==24); // Exact record path never resolves guest VA again.',
    '    assert(lookups==24); // Exact record path never resolves guest VA again.')
one('''    assert(!inputs[0]&&native==&physical&&physical.refs==2&&window.refs==1);
    assert(rc_backing_map_close(pool_backings,window.map)==RC_BACKING_OK);
    assert(physical.refs==2); // Native lifetime held after virtual window teardown.
    destroy_rec(NULL,native);
    assert(physical.refs==1);''',
'''    assert(!inputs[0]&&native==&physical&&physical.refs==2&&window.refs==1);
    destroy_rec(NULL,native);
    vertex_bindings(address,page,&window,&physical);
    assert(rc_backing_map_close(pool_backings,window.map)==RC_BACKING_OK);
    assert(physical.refs==1);''')
one('host_write[slice_start:slice_end] + "\\n" + source[protected:protected_end] + lookup + cases',
'''host_write[slice_start:slice_end] + "\\n" + source[protected:protected_end] + lookup +
                 draw_prefix + draw[vertices:vertex_bind_end] + draw_types + draw[provider:provider_end] + "\\n" +
                 draw[vertex_helpers:vertex_helpers_end] + cases''')
one('reused handles, protected CPU cutoff and release passed',
    'reused handles, protected CPU cutoff, selected vertex bind and release passed')
p.write_text(s)
