// Internal to gfx_shader.c. Build the scalar index slice once from the selected translated module.
// Unsupported control flow or an escaped descriptor pointer leaves the full-table proof in effect.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    PX_ENTRY=15, PX_TYPE_BOOL=20, PX_TYPE_INT=21, PX_TYPE_FLOAT=22, PX_TYPE_VECTOR=23,
    PX_TYPE_ARRAY=28, PX_TYPE_RUNTIME_ARRAY=29, PX_TYPE_STRUCT=30, PX_TYPE_POINTER=32,
    PX_TRUE=41, PX_FALSE=42, PX_CONST=43, PX_CONST_NULL=46, PX_FN=54, PX_PARAM=55,
    PX_END=56, PX_VAR=59, PX_LOAD=61, PX_STORE=62, PX_CHAIN=65, PX_IN_CHAIN=66,
    PX_DECORATE=71, PX_MEMBER_DECORATE=72, PX_COMPOSITE_EXTRACT=81, PX_COPY=83,
    PX_BITCAST=124, PX_ADD=128, PX_SUB=130, PX_MUL=132, PX_NOT=168, PX_SELECT=169,
    PX_EQ=170, PX_NE=171, PX_RSHIFT=194, PX_LSHIFT=196, PX_OR=197, PX_XOR=198,
    PX_AND=199, PX_LABEL=248, PX_EXT=12, PX_EXT_IMPORT=11
};
enum {
    PI_VALUE=1, PI_U32, PI_UMIN,
    PI_NODE_LIMIT=384, PI_RESULT_LIMIT=48, PI_CHAIN_LIMIT=10, PI_RECURSION_LIMIT=96,
    PI_DESCRIPTOR_BINDING=33, PI_DESCRIPTOR_SET=34, PI_ARRAY_STRIDE=6, PI_MEMBER_OFFSET=35,
    PI_STORAGE_UNIFORM_CONSTANT=0, PI_STORAGE_UNIFORM=2, PI_STORAGE_FUNCTION=7, PI_STORAGE_STORAGE_BUFFER=12
};
typedef struct {
    uint32_t constant;
    uint16_t op, a, b, c;
    const GfxShaderRes *resource;
    uint8_t resource_kind;
} PoolIndexNode;
typedef struct { uint16_t node, type; } PoolIndexResult;
typedef struct {
    uint16_t node_count, result_count;
    PoolIndexResult results[PI_RESULT_LIMIT];
    PoolIndexNode nodes[];
} ShaderPoolIndices;

typedef struct {
    const uint32_t *insn, *store, *terminator;
    uint32_t type, function, block, store_block, visited, binding, set, stride;
    uint16_t stores, node;
    uint8_t pool, visiting, escaped;
} PoolSpvId;
typedef struct {
    const uint32_t *words;
    uint64_t word_count;
    uint32_t bound, entry, first, visits;
    uint32_t *walk;
    PoolSpvId *ids;
    PoolIndexNode nodes[PI_NODE_LIMIT];
    PoolIndexResult results[PI_RESULT_LIMIT];
    uint16_t node_count, result_count;
    const GfxShaderRes *resources[GFX_RES_KINDS];
    int counts[GFX_RES_KINDS];
} PoolIndexBuilder;
static uint32_t pi_op(const uint32_t *inst) { return inst[0] & 0xffffu; }
static uint32_t pi_len(const uint32_t *inst) { return inst[0] >> 16; }
static PoolSpvId *pi_id(PoolIndexBuilder *p,uint32_t id) { return id && id<p->bound ? &p->ids[id] : NULL; }
static const uint32_t *pi_insn(PoolIndexBuilder *p,uint32_t id) {
    PoolSpvId *d=pi_id(p,id);
    return d ? d->insn : NULL;
}

static uint32_t pi_result_operand(uint32_t op) {
    switch (op) {
    case PX_TYPE_BOOL: case PX_TYPE_INT: case PX_TYPE_FLOAT: case PX_TYPE_VECTOR: case PX_TYPE_ARRAY:
    case PX_TYPE_RUNTIME_ARRAY: case PX_TYPE_STRUCT: case PX_TYPE_POINTER: case PX_LABEL: case PX_EXT_IMPORT:
        return 1;
    case PX_TRUE: case PX_FALSE: case PX_CONST: case PX_CONST_NULL: case PX_FN: case PX_PARAM: case PX_VAR:
    case PX_LOAD: case PX_CHAIN: case PX_IN_CHAIN: case PX_COPY: case PX_BITCAST: case PX_ADD: case PX_SUB: case PX_MUL:
    case PX_NOT: case PX_SELECT: case PX_EQ: case PX_NE: case PX_RSHIFT: case PX_LSHIFT: case PX_OR: case PX_XOR:
    case PX_AND: case PX_EXT: case PX_COMPOSITE_EXTRACT:
        return 2;
    default: return 0;
    }
}

static int pi_scalar(PoolIndexBuilder *p,uint32_t type) {
    const uint32_t *t=pi_insn(p,type);
    if (!t) return 0;
    if (pi_op(t)==PX_TYPE_BOOL) return 1;
    if ((pi_op(t)==PX_TYPE_INT || pi_op(t)==PX_TYPE_FLOAT) && pi_len(t)>2 && t[2]==32) return 32;
    return 0;
}

static int pi_visit_block(PoolIndexBuilder *p,uint32_t block,uint32_t stop,uint32_t *pending) {
    PoolSpvId *label=pi_id(p,block);
    if (!label || !label->insn || pi_op(label->insn)!=PX_LABEL || label->function!=p->entry) return 0;
    if (block!=stop && label->visited!=p->visits) {
        label->visited=p->visits;
        p->walk[(*pending)++]=block;
    }
    return 1;
}

// A single store can be outside the entry block. Its value consists only of exact non-invocation inputs,
// but it must execute before every load that supplies a descriptor index. Search for any path that
// reaches the load without crossing the store. Unsupported terminators leave the whole-kind fallback.
static int pi_store_dominates(PoolIndexBuilder *p,const PoolSpvId *ptr,const PoolSpvId *load) {
    if (ptr->stores!=1 || ptr->escaped || ptr->function!=p->entry || load->function!=p->entry ||
        !ptr->store_block || !load->block) return 0;
    if (ptr->store_block==load->block) return ptr->store<load->insn;
    if (ptr->store_block==p->first) return 1;
    if (!p->walk) {
        p->walk=malloc((size_t)p->bound*sizeof *p->walk);
        if (!p->walk) return 0;
    }
    if (!++p->visits) return 0;
    uint32_t pending=0;
    if (!pi_visit_block(p,p->first,ptr->store_block,&pending)) return 0;
    while (pending) {
        uint32_t at=p->walk[--pending];
        if (at==load->block) return 0;
        const uint32_t *end=pi_id(p,at)->terminator;
        if (!end) return 0;
        uint32_t n=pi_len(end);
        switch (pi_op(end)) {
        case 249: // OpBranch
            if (n!=2 || !pi_visit_block(p,end[1],ptr->store_block,&pending)) return 0;
            break;
        case 250: // OpBranchConditional
            if ((n!=4 && n!=6) || !pi_visit_block(p,end[2],ptr->store_block,&pending) ||
                !pi_visit_block(p,end[3],ptr->store_block,&pending)) return 0;
            break;
        case 251: { // OpSwitch with one 32-bit literal for each label
            const PoolSpvId *selector=n>=3 ? pi_id(p,end[1]) : NULL;
            if (!selector || pi_scalar(p,selector->type)!=32 || !(n&1) ||
                !pi_visit_block(p,end[2],ptr->store_block,&pending)) return 0;
            for (uint32_t i=4;i<n;i+=2)
                if (!pi_visit_block(p,end[i],ptr->store_block,&pending)) return 0;
            break;
        }
        case 252: case 253: case 254: case 255: case 4416: // Return, discard, or unreachable
            break;
        default: return 0;
        }
    }
    return 1;
}

static uint16_t pi_node(PoolIndexBuilder *p,PoolIndexNode n) {
    for (uint16_t i=1;i<p->node_count;++i) {
        const PoolIndexNode *t=&p->nodes[i];
        if (t->op==n.op && t->a==n.a && t->b==n.b && t->c==n.c && t->constant==n.constant &&
            t->resource==n.resource && t->resource_kind==n.resource_kind) return i;
    }
    if (p->node_count>=PI_NODE_LIMIT) return 0;
    p->nodes[p->node_count]=n;
    return p->node_count++;
}
static uint16_t pi_literal(PoolIndexBuilder *p,uint32_t value) {
    return pi_node(p,(PoolIndexNode){.op=PI_VALUE,.constant=value});
}

static int pi_struct_offset(PoolIndexBuilder *p,uint32_t type,uint32_t member,uint32_t *offset) {
    // SPIR-V decorations precede definitions. Resolve only the literal Offset on a known struct member.
    for (uint64_t k=5;k<p->word_count;) {
        const uint32_t *i=p->words+k;
        if (pi_op(i)==PX_MEMBER_DECORATE && pi_len(i)==5 && i[1]==type && i[2]==member && i[3]==PI_MEMBER_OFFSET) {
            *offset=i[4];
            return 1;
        }
        k+=pi_len(i);
    }
    return 0;
}

static uint16_t pi_expression(PoolIndexBuilder *,uint32_t id,uint32_t depth);

// Uniform and StorageBuffer access chains share SPIR-V's explicit layouts. Only exact scalar 32-bit loads
// from reflected read-only buffers qualify; array/vector strides are on their real decorated type.
static uint16_t pi_buffer_load(PoolIndexBuilder *p,const uint32_t *chain,uint32_t depth) {
    uint32_t length=pi_len(chain);
    if (length<5 || length>4+PI_CHAIN_LIMIT) return 0;
    PoolSpvId *base=pi_id(p,chain[3]);
    if (!base || !base->insn || pi_op(base->insn)!=PX_VAR || pi_len(base->insn)<4 || base->set ||
        !base->binding || (base->insn[3]!=PI_STORAGE_UNIFORM && base->insn[3]!=PI_STORAGE_STORAGE_BUFFER)) return 0;
    int kind=-1;
    const GfxShaderRes *resource=NULL;
    for (int k=GFX_RES_UBO;k<=GFX_RES_SSBO;++k)
        for (int i=0;i<p->counts[k];++i) if ((uint32_t)p->resources[k][i].binding+1==base->binding) {
            if (resource) return 0;
            kind=k;
            resource=&p->resources[k][i];
        }
    if (!resource || (kind==GFX_RES_SSBO && ((resource->flags&1) || resource->cbuf_slot==0x40))) return 0;
    const uint32_t *pointer=pi_insn(p,base->type);
    if (!pointer || pi_op(pointer)!=PX_TYPE_POINTER || pi_len(pointer)!=4) return 0;
    uint32_t type=pointer[3];
    uint16_t offset=pi_literal(p,0);
    for (uint32_t x=4;offset && x<length;++x) {
        const uint32_t *t=pi_insn(p,type);
        if (!t) return 0;
        uint16_t add=0;
        if (pi_op(t)==PX_TYPE_STRUCT) {
            const uint32_t *member=pi_insn(p,chain[x]);
            uint32_t at,off;
            if (!member || pi_op(member)!=PX_CONST || pi_len(member)!=4) return 0;
            at=member[3];
            if (at>=pi_len(t)-2 || !pi_struct_offset(p,type,at,&off)) return 0;
            type=t[2+at];
            add=pi_literal(p,off);
        } else {
            uint32_t step=pi_id(p,type)->stride, count=0;
            if (pi_op(t)==PX_TYPE_VECTOR && pi_len(t)==4 && pi_scalar(p,t[2])==32) {
                step=4;
                count=t[3];
            } else if (pi_op(t)==PX_TYPE_ARRAY && pi_len(t)==4) {
                const uint32_t *n=pi_insn(p,t[3]);
                if (!n || pi_op(n)!=PX_CONST || pi_len(n)!=4 || !n[3]) return 0;
                count=n[3];
            } else if (pi_op(t)!=PX_TYPE_RUNTIME_ARRAY) return 0;
            if (!step) return 0;
            type=t[2];
            uint16_t index=pi_expression(p,chain[x],depth+1);
            if (!index) return 0;
            // Checked address arithmetic is separate from modulo arithmetic in the shader value slice.
            add=pi_node(p,(PoolIndexNode){.op=PX_IN_CHAIN,.a=index,.constant=step,.b=0});
            if (add && count)
                add=pi_node(p,(PoolIndexNode){.op=PX_COMPOSITE_EXTRACT,.a=add,.constant=count,.b=index});
        }
        if (!add) return 0;
        offset=pi_node(p,(PoolIndexNode){.op=PX_CHAIN,.a=offset,.b=add});
    }
    if (!offset || pi_scalar(p,type)!=32) return 0;
    return pi_node(p,(PoolIndexNode){.op=PI_U32,.a=offset,.resource=resource,.resource_kind=(uint8_t)kind});
}

static uint16_t pi_expression(PoolIndexBuilder *p,uint32_t id,uint32_t depth) {
    PoolSpvId *d=pi_id(p,id);
    if (!d || !d->insn || !pi_scalar(p,d->type) || depth>=PI_RECURSION_LIMIT || d->visiting) return 0;
    if (d->node) return d->node;
    d->visiting=1;
    const uint32_t *i=d->insn;
    uint32_t op=pi_op(i), length=pi_len(i);
    uint16_t out=0,a,b,c;
    switch (op) {
    case PX_TRUE: case PX_FALSE: case PX_CONST_NULL:
        out=pi_literal(p,op==PX_TRUE);
        break;
    case PX_CONST:
        if (length==4) out=pi_literal(p,i[3]);
        break;
    case PX_LOAD: {
        if (length!=4) break;
        PoolSpvId *ptr=pi_id(p,i[3]);
        if (!ptr || !ptr->insn) break;
        uint32_t storage=pi_op(ptr->insn);
        if (storage==PX_VAR && pi_len(ptr->insn)>=4 && ptr->insn[3]==PI_STORAGE_FUNCTION) {
            if (pi_store_dominates(p,ptr,d))
                out=pi_expression(p,ptr->store[2],depth+1);
        } else if (storage==PX_CHAIN || storage==PX_IN_CHAIN) {
            out=pi_buffer_load(p,ptr->insn,depth+1);
        }
        break;
    }
    case PX_COPY: case PX_BITCAST:
        if (length==4 && pi_id(p,i[3]) && pi_scalar(p,pi_id(p,i[3])->type)==pi_scalar(p,d->type))
            out=pi_expression(p,i[3],depth+1);
        break;
    case PX_NOT:
        if (length==4 && (a=pi_expression(p,i[3],depth+1)))
            out=pi_node(p,(PoolIndexNode){.op=PX_NOT,.a=a});
        break;
    case PX_SELECT:
        if (length==6 && (a=pi_expression(p,i[3],depth+1)) && (b=pi_expression(p,i[4],depth+1)) &&
            (c=pi_expression(p,i[5],depth+1))) out=pi_node(p,(PoolIndexNode){.op=PX_SELECT,.a=a,.b=b,.c=c});
        break;
    case PX_EXT: {
        if (length!=7 || i[4]!=38) break;   // GLSL.std.450 UMin
        const uint32_t *ext=pi_insn(p,i[3]);
        static const char name[]="GLSL.std.450";
        if (ext && pi_op(ext)==PX_EXT_IMPORT && (pi_len(ext)-2)*4>=sizeof name && !memcmp(ext+2,name,sizeof name) &&
            (a=pi_expression(p,i[5],depth+1)) && (b=pi_expression(p,i[6],depth+1)))
            out=pi_node(p,(PoolIndexNode){.op=PI_UMIN,.a=a,.b=b});
        break;
    }
    case PX_ADD: case PX_SUB: case PX_MUL: case PX_EQ: case PX_NE: case PX_RSHIFT: case PX_LSHIFT:
    case PX_OR: case PX_XOR: case PX_AND:
        if (length==5 && (a=pi_expression(p,i[3],depth+1)) && (b=pi_expression(p,i[4],depth+1)))
            out=pi_node(p,(PoolIndexNode){.op=(uint16_t)op,.a=a,.b=b});
        break;
    default: break;
    }
    d->visiting=0;
    d->node=out;
    return out;
}

static int pi_local_reference(uint32_t op,uint32_t operand,uint32_t length) {
    // These are literals, annotations or declaration result IDs, not uses of a descriptor or local pointer.
    if (operand==pi_result_operand(op)) return 0;
    switch (op) {
    case PX_ENTRY: case PX_DECORATE: case PX_MEMBER_DECORATE:
    case 5: case 6: case 7: case 8: case 10: case 16: case 17:
    case 3: case 4: case 14:       // handled before the scan
        return 0;
    case PX_EXT_IMPORT: case PX_CONST: case PX_CONST_NULL: return 0;
    case PX_VAR: return operand>=4;
    case PX_LOAD: return operand==3;
    case PX_STORE: return operand<=2;
    case PX_EXT: return operand>=5;
    case PX_COMPOSITE_EXTRACT: return operand==3;
    case 79: return operand==3 || operand==4;     // OpVectorShuffle
    case 80: return operand>=3;                   // OpCompositeConstruct
    case 82: return operand==3 || operand==4;      // OpCompositeInsert
    case 87: case 88: case 89: case 90: case 91: case 92: case 93: case 94: case 95: case 96: case 97:
        return operand!=((op==89 || op==90 || op==93 || op==94 || op==97)?6u:5u);
    case 246: return operand<3;                    // OpLoopMerge
    case 247: return operand==1;                   // OpSelectionMerge
    case 250: return operand<=3;                   // OpBranchConditional
    case 251: return operand<3 || (operand&1)==0;   // OpSwitch 32-bit generated labels. Split-wide falls back.
    default: return operand<length;
    }
}

static ShaderPoolIndices *shader_pool_indices_build(const uint32_t *words,uint64_t count,
    const GfxShaderRes *const resources[GFX_RES_KINDS],const int counts[GFX_RES_KINDS]) {
    if (!words || count<5 || words[0]!=0x07230203 || words[3]>262144u) return NULL;
    int pooled=0;
    for (int i=0;i<counts[GFX_RES_TEX];++i) pooled+=resources[GFX_RES_TEX][i].pool==1;
    if (!pooled) return NULL;
    PoolIndexBuilder p={.words=words,.word_count=count,.bound=words[3],.node_count=1};
    memcpy(p.resources,resources,sizeof p.resources);
    memcpy(p.counts,counts,sizeof p.counts);
    p.ids=calloc(p.bound,sizeof *p.ids);
    if (!p.ids) return NULL;
    ShaderPoolIndices *plan=NULL;
    uint32_t function=0,block=0;
    for (uint64_t k=5;k<count;) {
        const uint32_t *i=words+k;
        uint32_t op=pi_op(i),len=pi_len(i),rd=pi_result_operand(op);
        if (!len || k+len>count || (rd && rd>=len)) goto done;
        if (op==PX_ENTRY) {
            if (p.entry || len<4) goto done;
            p.entry=i[2];
        }
        if (op==PX_FN) function=i[2],block=0;
        if (op==PX_LABEL) {
            block=i[1];
            if (function==p.entry && !p.first) p.first=block;
        }
        if (op==PX_END) function=block=0;
        if (rd) {
            PoolSpvId *id=pi_id(&p,i[rd]);
            if (!id || id->insn) goto done;
            id->insn=i;
            id->function=function;
            id->block=block;
            id->type=rd==2?i[1]:0;
        }
        if (op==PX_DECORATE && len==4) {
            PoolSpvId *id=pi_id(&p,i[1]);
            if (!id) goto done;
            if (i[2]==PI_DESCRIPTOR_BINDING && i[3]<UINT16_MAX) id->binding=i[3]+1;
            if (i[2]==PI_DESCRIPTOR_SET) id->set=i[3];
            if (i[2]==PI_ARRAY_STRIDE) id->stride=i[3];
        }
        if (op==PX_STORE && len>=3) {
            PoolSpvId *ptr=pi_id(&p,i[1]);
            if (!ptr) goto done;
            if (ptr->stores<UINT16_MAX) ++ptr->stores;
            ptr->store=i;
            ptr->store_block=block;
            if (function!=p.entry || !block || len!=3) ptr->escaped=1;
        }
        if ((op>=249 && op<=255) || op==4416) {
            PoolSpvId *label=pi_id(&p,block);
            if (!label || label->terminator) goto done;
            label->terminator=i;
        }
        k+=len;
    }
    if (!p.entry || !p.first) goto done;
    for (uint32_t id=1;id<p.bound;++id) {
        PoolSpvId *v=&p.ids[id];
        if (!v->insn || !v->binding || v->set || pi_op(v->insn)!=PX_VAR || pi_len(v->insn)<4) continue;
        for (int j=0;j<counts[GFX_RES_TEX];++j) if (resources[GFX_RES_TEX][j].pool==1 &&
            (uint32_t)resources[GFX_RES_TEX][j].binding+1==v->binding) {
            if (v->insn[3]!=PI_STORAGE_UNIFORM_CONSTANT) goto done;
            v->pool=1;
            --pooled;
        }
    }
    if (pooled) goto done;
    for (uint64_t k=5;k<count;) {
        const uint32_t *i=words+k;
        uint32_t op=pi_op(i),len=pi_len(i);
        for (uint32_t x=1;x<len;++x) {
            PoolSpvId *id=pi_id(&p,i[x]);
            if (!id || !id->insn || pi_op(id->insn)!=PX_VAR || !pi_local_reference(op,x,len)) continue;
            if (id->pool) {
                if ((op!=PX_CHAIN && op!=PX_IN_CHAIN) || x!=3 || len!=5) goto done;
            } else if (pi_len(id->insn)>=4 && id->insn[3]==PI_STORAGE_FUNCTION &&
                !((op==PX_LOAD && x==3) || (op==PX_STORE && x==1))) id->escaped=1;
        }
        k+=len;
    }
    for (uint64_t k=5;k<count;) {
        const uint32_t *i=words+k;
        uint32_t op=pi_op(i),len=pi_len(i);
        PoolSpvId *base=(op==PX_CHAIN||op==PX_IN_CHAIN)&&len==5?pi_id(&p,i[3]):NULL;
        if (base && base->pool) {
            uint16_t index=pi_expression(&p,i[4],0);
            if (!index) goto done;
            const GfxShaderRes *resources=p.resources[GFX_RES_TEX];
            uint16_t type=UINT16_MAX;
            for (int j=0;j<p.counts[GFX_RES_TEX];++j)
                if (resources[j].pool==1 && (uint32_t)resources[j].binding+1==base->binding) type=resources[j].type;
            if (type==UINT16_MAX) goto done;
            uint16_t found=0;
            while (found<p.result_count && (p.results[found].node!=index || p.results[found].type!=type)) ++found;
            if (found==p.result_count) {
                if (p.result_count==PI_RESULT_LIMIT) goto done;
                p.results[p.result_count++]=(PoolIndexResult){index,type};
            }
        }
        k+=len;
    }
    if (!p.result_count) goto done;
    plan=malloc(sizeof *plan+(size_t)p.node_count*sizeof *plan->nodes);
    if (plan) {
        plan->node_count=p.node_count;
        plan->result_count=p.result_count;
        memcpy(plan->results,p.results,p.result_count*sizeof *p.results);
        memcpy(plan->nodes,p.nodes,p.node_count*sizeof *p.nodes);
    }
done:
    free(p.walk);
    free(p.ids);
    return plan;
}

static int shader_pool_indices_eval(const ShaderPoolIndices *plan,GfxShaderPoolReadWord read,void *context,
                                    GfxShaderPoolIndex *out,uint32_t capacity,uint32_t *count) {
    if (count) *count=0;
    if (!plan || !read || !out || !count || capacity<plan->result_count) return 0;
    uint32_t values[PI_NODE_LIMIT]={0};
    uint8_t ready[PI_NODE_LIMIT]={0};
    ready[0]=1;  // Unused operands do not stand for a read.
    for (uint16_t i=1;i<plan->node_count;++i) {
        const PoolIndexNode *n=&plan->nodes[i];
        if (!ready[n->a]) continue;
        uint32_t a=values[n->a],v=0;
        uint16_t second=n->op==PX_SELECT && !a ? n->c : n->b;
        if (!ready[second]) continue;
        uint32_t b=values[second];
        switch (n->op) {
        case PI_VALUE: v=n->constant; break;
        case PI_U32: {
            int captured=read(context,n->resource_kind,n->resource,a,&v);
            if (captured==2) continue;
            if (captured!=1) return 0;
            break;
        }
        case PI_UMIN: v=a<b?a:b; break;
        case PX_CHAIN: if (b>UINT32_MAX-a) return 0; v=a+b; break;
        case PX_IN_CHAIN: if (a>UINT32_MAX/n->constant) return 0; v=a*n->constant; break;
        case PX_COMPOSITE_EXTRACT: if (b>=n->constant) return 0; v=a; break;
        case PX_ADD: v=a+b; break;
        case PX_SUB: v=a-b; break;
        case PX_MUL: v=a*b; break;
        case PX_LSHIFT: if (b>=32) return 0; v=a<<b; break;
        case PX_RSHIFT: if (b>=32) return 0; v=a>>b; break;
        case PX_NOT: v=!a; break;
        case PX_EQ: v=a==b; break;
        case PX_NE: v=a!=b; break;
        case PX_OR: v=a|b; break;
        case PX_XOR: v=a^b; break;
        case PX_AND: v=a&b; break;
        case PX_SELECT: v=b; break;
        default: return 0;
        }
        values[i]=v;
        ready[i]=1;
    }
    for (uint16_t i=0;i<plan->result_count;++i)
        if (!ready[plan->results[i].node]) return 2;
    for (uint16_t i=0;i<plan->result_count;++i)
        out[i]=(GfxShaderPoolIndex){.type=plan->results[i].type,.index=values[plan->results[i].node]};
    *count=plan->result_count;
    return 1;
}

