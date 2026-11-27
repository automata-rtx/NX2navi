from pathlib import Path
d=Path('build/private-buffer-source')
p=d/'runtime/vk_exec_draw.c'
s=p.read_text()
a='''    const GraphicsVertices *primary = draw && draw->activated && !draw->compatibility && MQ.fence == ex->fence
        ? &draw->vertices : NULL;'''
b='''    const GraphicsVertices *primary = draw && draw->activated && !draw->compatibility && MQ.fence == ex->fence &&
        !rc_registry_position_compare(draw->read_position, vk_exec_resource_position()) ? &draw->vertices : NULL;'''
assert s.count(a)==1
s=s.replace(a,b)
a='''        if (captured && (primary->exact & bit) && captured->input.address == range->address &&
            captured->input.size == range->size) {'''
b='''        if (captured && (primary->exact & bit)) {'''
assert s.count(a)==1
p.write_text(s.replace(a,b))
p=d/'tests/indirect_span_capture_check.py'
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1, (a,s.count(a))
    s=s.replace(a,b)
one('draw = (ROOT / "runtime/vk_exec_draw.c").read_text()',
'''draw = (ROOT / "runtime/vk_exec_draw.c").read_text()
motion = draw.index("static uint32_t mo_vertex_buffers(")
motion_end = draw.index("\\n}", motion) + 2''')
one('    VkCommandBuffer cb;\n    DrawCtx *dc;', '    VkCommandBuffer cb;\n    uint64_t fence;\n    DrawCtx *dc;')
one('''    unsigned opcode;
    int mesh;
    VkPipeState state;''','''    unsigned opcode;
    int mesh,activated,compatibility;
    VkPipeState state;''')
one('''} VkExecGraphicsDraw;
"""
cases = r"""''','''} VkExecGraphicsDraw;
static const VkExecGraphicsDraw *graphics_current;
typedef struct {VkBuffer b[17];VkDeviceSize o[17],sz[17],str[17];} MoVb;
static struct {
    MoVb *vb;
    int nvb,cvb,vlegacy;
    uint64_t vgen,fence;
    uint32_t vused;
    NVNbufferRange vin[16];
} MQ;
#define mo_grow grow
"""
cases = r"""''')
one('    VkExec ex={.dc=&context};','    VkExec ex={.dc=&context,.fence=11};')
one('''    assert(batch.ninput_providers==1&&physical->refs==2); // Actual batch holds one native owner.
    vk_exec_graphics_vertices_release(&draw.vertices);''','''    assert(batch.ninput_providers==1&&physical->refs==2); // Actual batch holds one native owner.
    VkPipeState motion_state=ex.pipe;
    a=(va_st){.fmt=1,.stream=3};
    memcpy(&motion_state.vattr[2],&a,sizeof a);
    draw.activated=1;
    graphics_current=&draw;
    MQ.fence=ex.fence;
    PoolRec successor={.kind=POOL_IMPORT,.buf=(VkBuffer)(uintptr_t)94,.refs=1,.lo=address,
                       .import_lo=address,.size=page*4};
    pool_index.buf=&successor;
    uint32_t motion=mo_vertex_buffers(&ex,&motion_state,&info);
    assert(MQ.vb[motion].b[2]==physical->buf&&MQ.vb[motion].b[3]==successor.buf&&raw_resolves==1);
    MQ.fence++;
    motion=mo_vertex_buffers(&ex,&motion_state,&info);
    assert(MQ.vb[motion].b[2]==successor.buf&&MQ.vb[motion].b[3]==successor.buf&&raw_resolves==3);
    free(MQ.vb);
    graphics_current=NULL;
    pool_index.buf=window;
    raw_resolves=raw_uses=0;
    vk_exec_graphics_vertices_release(&draw.vertices);''')
one('draw[vertex_helpers:vertex_helpers_end] + cases',
    'draw[vertex_helpers:vertex_helpers_end] + draw[motion:motion_end] + "\\n" + cases')
p.write_text(s)
