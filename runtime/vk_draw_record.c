// A bounded SPIR-V rewrite of uniform loads into per-draw device-address records. Unsupported pointer uses reject
// that bank; untouched instructions, including every guest arithmetic instruction and decoration, retain their words.
#include "vk_draw_record.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    OName=5, OExtension=10, OMemoryModel=14, OEntryPoint=15, OCapability=17,
    OTypeBool=20, OTypeInt=21, OTypeFloat=22, OTypeVector=23, OTypeArray=28, OTypeStruct=30,
    OTypePointer=32, OConstant=43, OConstantNull=46, OFunction=54, OVariable=59, OLoad=61,
    OAccessChain=65, OInBoundsAccessChain=66, ODecorate=71, OMemberDecorate=72,
    OCompositeConstruct=80, OCopyObject=83, OUConvert=113, OConvertUToPtr=120, OBitcast=124, OIAdd=128,
    OLogicalAnd=167, OSelect=169, OINotEqual=171, OUGreaterThanEqual=174
};
enum { SUniform=2, SPush=9, SPhysical=5349, DBlock=2, DStride=6, DBinding=33, DSet=34, DOffset=35 };
enum { CInt64=11, CPhysical=5347, APhysical=5348 };
#define DR_BOUND_LIMIT (1u << 22)

typedef struct {
    uint32_t at, type, pointee, sc, stride, set, binding, bank, offset;
    uint64_t constant;
    uint8_t op, constant_ok, block, selected, pointer, bad;
} Id;
typedef struct {
    const uint32_t *w;
    uint64_t n;
    uint32_t bound, stage, variable[VK_DRAW_RECORD_MAX_BINDINGS];
    uint64_t function_at;
    Id *id;
    VkDrawRecordAnalysis a;
} Scan;
typedef struct { uint32_t *w; size_t n, cap; int fail; } Buf;

_Static_assert(sizeof(VkDrawRecordHeader)==16 && sizeof(VkDrawRecordRow)==16 && sizeof(VkDrawRecordPush)==16,
               "draw record ABI size");

static int error(char *err, size_t cap, const char *fmt, ...) {
    if (err && cap) { va_list ap; va_start(ap,fmt); vsnprintf(err,cap,fmt,ap); va_end(ap); }
    return 0;
}
const char *vk_draw_record_reason(uint32_t r) {
    static const char *const names[]={"eligible","unsupported block layout","dynamic index","unsupported load type",
                                      "pointer escapes load/access chain","unsupported decoration","no loads"};
    return r<VK_DR_REASON_COUNT?names[r]:"unknown";
}

int vk_draw_record_targets_parse(const char *text, uint8_t targets[VK_DRAW_RECORD_MAX_TARGETS][32]) {
    if (!text || !targets || !*text) return 0;
    uint8_t parsed[VK_DRAW_RECORD_MAX_TARGETS][32];
    int count = 0;
    for (;;) {
        if (count == VK_DRAW_RECORD_MAX_TARGETS) return 0;
        for (int j = 0; j < 64; j++) {
            unsigned char c = (unsigned char)*text++;
            unsigned digit = c >= '0' && c <= '9' ? (unsigned)(c - '0') :
                             c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) : 16;
            if (digit == 16) return 0;
            if (j & 1) parsed[count][j / 2] |= (uint8_t)digit;
            else parsed[count][j / 2] = (uint8_t)(digit << 4);
        }
        for (int i = 0; i < count; i++)
            if (!memcmp(parsed[i], parsed[count], 32)) return 0;
        count++;
        if (!*text) {
            memcpy(targets, parsed, (size_t)count * 32);
            return count;
        }
        if (*text++ != ',') return 0;
    }
}

static void put(Buf *b,const uint32_t *w,size_t n) {
    if (b->fail || n>SIZE_MAX/4-b->n) { b->fail=1; return; }
    if (b->n+n>b->cap) {
        size_t cap=b->n+n+256;
        if (cap>SIZE_MAX/4) { b->fail=1; return; }
        uint32_t *p=realloc(b->w,cap*4);
        if (!p) { b->fail=1; return; }
        b->w=p; b->cap=cap;
    }
    memcpy(b->w+b->n,w,n*4); b->n+=n;
}
static void ins(Buf *b,uint32_t op,const uint32_t *a,size_t n) {
    uint32_t h=(uint32_t)(n+1)<<16|op; put(b,&h,1); put(b,a,n);
}
#define I(b,op,...) ins((b),(op),(uint32_t[]){__VA_ARGS__},sizeof((uint32_t[]){__VA_ARGS__})/4)
static int valid(const Scan *s,uint32_t id) { return id && id<s->bound; }
static void reject(Scan *s,uint32_t bank,uint32_t reason) {
    if (bank && bank<=s->a.n_bindings && !s->a.bindings[bank-1].reason) s->a.bindings[bank-1].reason=reason;
}
static int offset_member(const Scan *s,uint32_t type,uint32_t member,uint32_t *offset) {
    int found=0;
    for (uint64_t i=5;i<s->function_at;) {
        uint32_t l=s->w[i]>>16,op=s->w[i]&65535;
        if (op==OMemberDecorate && l>=4 && s->w[i+1]==type && s->w[i+2]==member) {
            // Matrices, built-ins and other layout rules are outside this first conversion.
            if (l!=5 || s->w[i+3]!=DOffset || found) return 0;
            *offset=s->w[i+4]; found=1;
        }
        i+=l;
    }
    return found;
}
static int scalar32(const Scan *s,uint32_t type) {
    if (!valid(s,type)) return 0;
    const Id *d=&s->id[type];
    return (d->op==OTypeInt || d->op==OTypeFloat) && s->w[d->at+2]==32;
}
static uint32_t components(const Scan *s,uint32_t type) {
    if (scalar32(s,type)) return 1;
    if (!valid(s,type) || s->id[type].op!=OTypeVector) return 0;
    uint32_t at=s->id[type].at,n=s->w[at+3];
    return n>=2 && n<=4 && scalar32(s,s->w[at+2])?n:0;
}
static int chain(Scan *s,uint64_t at,uint32_t l) {
    const uint32_t *a=s->w+at;
    if (l<5 || !valid(s,a[1]) || !valid(s,a[2]) || !valid(s,a[3])) return 0;
    Id *out=&s->id[a[2]],*base=&s->id[a[3]];
    if (!base->pointer) return 1;
    out->pointer=1; out->bank=base->bank; out->bad=base->bad;
    uint32_t type=base->pointee;
    uint64_t off=base->offset;
    for (uint32_t j=4;j<l;j++) {
        if (!valid(s,a[j]) || !s->id[a[j]].constant_ok) {
            reject(s,base->bank,VK_DR_DYNAMIC_INDEX); out->bad=1; break;
        }
        uint64_t index=s->id[a[j]].constant;
        if (!valid(s,type)) { out->bad=1; break; }
        Id *t=&s->id[type]; const uint32_t *tw=s->w+t->at;
        if (t->op==OTypeStruct) {
            uint32_t n=(tw[0]>>16)-2,mo;
            if (index>=n || !offset_member(s,type,(uint32_t)index,&mo)) { out->bad=1; break; }
            off+=mo; type=tw[2+(uint32_t)index];
        } else if (t->op==OTypeArray) {
            if (!t->stride || !valid(s,tw[3]) || !s->id[tw[3]].constant_ok || index>=s->id[tw[3]].constant ||
                index>UINT32_MAX/t->stride) { out->bad=1; break; }
            off+=index*t->stride; type=tw[2];
        } else if (t->op==OTypeVector) {
            if (!scalar32(s,tw[2]) || index>=tw[3]) { out->bad=1; break; }
            off+=index*4; type=tw[2];
        } else { out->bad=1; break; }
        if (off>UINT32_MAX || (off&3)) { out->bad=1; break; }
    }
    Id *pt=&s->id[a[1]];
    if (pt->op!=OTypePointer || pt->sc!=SUniform || (!out->bad && pt->pointee!=type)) out->bad=1;
    if (out->bad) reject(s,base->bank,VK_DR_LAYOUT);
    out->type=a[1]; out->pointee=type; out->offset=(uint32_t)off;
    return 1;
}

static int scan(Scan *s,const uint32_t *w,uint64_t n,char *err,size_t cap) {
    memset(s,0,sizeof *s); s->w=w; s->n=n; s->stage=~0u;
    if (!w || n<5 || n>UINT32_MAX || w[0]!=0x07230203 || w[3]<1 || w[3]>DR_BOUND_LIMIT)
        return error(err,cap,"invalid SPIR-V header or size");
    s->bound=w[3]; s->id=calloc(s->bound,sizeof *s->id);
    if (!s->id) return error(err,cap,"out of memory");
    for (uint32_t i=0;i<s->bound;i++) s->id[i].set=s->id[i].binding=UINT32_MAX;
    uint32_t entries=0,models=0;
    for (uint64_t i=5;i<n;) {
        uint32_t l=w[i]>>16,op=w[i]&65535,id=0;
        if (!l || i+l>n) return error(err,cap,"malformed SPIR-V instruction");
        if (op==OEntryPoint) {
            if (l<4) return error(err,cap,"malformed entry point");
            entries++; s->stage=w[i+1];
        } else if (op==OMemoryModel) {
            if (l!=3 || (w[i+1]!=0 && w[i+1]!=APhysical) || w[i+2]!=1)
                return error(err,cap,"unsupported addressing or memory model");
            models++;
        }
        if (op==OFunction && !s->function_at) s->function_at=i;
        if ((op>=OTypeBool && op<=OTypePointer)) id=l>=2?w[i+1]:0;
        else if (op==OConstant || op==OConstantNull || op==OVariable) id=l>=3?w[i+2]:0;
        if (id) {
            if (!valid(s,id) || s->id[id].at) return error(err,cap,"invalid or duplicate definition");
            Id *d=&s->id[id]; d->op=(uint8_t)op; d->at=(uint32_t)i;
            if (op==OTypeInt && l!=4) return error(err,cap,"malformed integer type");
            if (op==OTypeFloat && l!=3) return error(err,cap,"malformed float type");
            if (op==OTypeVector && l!=4) return error(err,cap,"malformed vector type");
            if (op==OTypeArray && l!=4) return error(err,cap,"malformed array type");
            if (op==OTypePointer) {
                if (l!=4) return error(err,cap,"malformed pointer type");
                d->sc=w[i+2]; d->pointee=w[i+3];
            }
            if (op==OVariable) {
                if (l<4 || !valid(s,w[i+1])) return error(err,cap,"malformed variable");
                d->type=w[i+1]; d->sc=w[i+3];
                if (d->sc==SPush) return error(err,cap,"module already declares push constants");
            }
            if (op==OConstant || op==OConstantNull) {
                d->type=w[i+1];
                if (valid(s,d->type) && s->id[d->type].op==OTypeInt && w[s->id[d->type].at+2]==32 &&
                    ((op==OConstant && l==4) || (op==OConstantNull && l==3))) {
                    d->constant_ok=1; d->constant=op==OConstant?w[i+3]:0;
                }
            }
        }
        if (op==ODecorate && l>=3 && valid(s,w[i+1])) {
            Id *d=&s->id[w[i+1]];
            if (w[i+2]==DBlock && l==3) d->block=1;
            else if (l==4 && w[i+2]==DStride) d->stride=w[i+3];
            else if (l==4 && w[i+2]==DSet) d->set=w[i+3];
            else if (l==4 && w[i+2]==DBinding) d->binding=w[i+3];
        }
        i+=l;
    }
    if (entries!=1 || models!=1 || (s->stage!=0 && s->stage!=4) || !s->function_at)
        return error(err,cap,"requires one vertex or fragment entry point");
    s->a.stage=s->stage;
    for (uint32_t i=1;i<s->bound;i++) {
        Id *v=&s->id[i];
        if (v->op!=OVariable || v->sc!=SUniform || !valid(s,v->type)) continue;
        Id *p=&s->id[v->type];
        if (p->op!=OTypePointer || !valid(s,p->pointee) || !s->id[p->pointee].block) continue;
        if (s->a.n_bindings==VK_DRAW_RECORD_MAX_BINDINGS) return error(err,cap,"too many uniform blocks");
        uint32_t k=s->a.n_bindings++;
        s->variable[k]=i; v->pointer=1; v->bank=k+1; v->pointee=p->pointee;
        s->a.bindings[k]=(VkDrawRecordBinding){v->set,v->binding,k,0,0,0};
        if (v->set==UINT32_MAX || v->binding==UINT32_MAX || p->sc!=SUniform || w[v->at]>>16!=4)
            reject(s,k+1,VK_DR_LAYOUT);
        for (uint32_t j=0;j<k;j++)
            if (s->a.bindings[j].set==v->set && s->a.bindings[j].binding==v->binding)
                return error(err,cap,"duplicate uniform binding");
    }
    for (uint64_t i=s->function_at;i<n;) {
        uint32_t op=w[i]&65535,l=w[i]>>16;
        if ((op==OAccessChain || op==OInBoundsAccessChain) && !chain(s,i,l))
            return error(err,cap,"malformed access chain");
        i+=l;
    }
    // Conservative use whitelist: a pointer never escapes to a phi, parameter, copy, memory store or unknown opcode.
    // Ambiguous literal words equal to an ID can only reject an otherwise safe bank, never admit an unsafe use.
    for (uint64_t i=5;i<n;) {
        uint32_t op=w[i]&65535,l=w[i]>>16;
        for (uint32_t j=1;j<l;j++) {
            // Global type/constant definitions cannot reference a variable pointer. Debug strings, member offsets,
            // descriptor numbers and decoration enums are literals, not uses of IDs that happen to share a value.
            if (i<s->function_at) {
                if (op==OName || op==ODecorate) { if (j!=1) continue; }
                else if (op==OVariable) { if (j!=2 && j!=4) continue; }
                else if (op==OEntryPoint) continue; // removal parses the actual interface after its string
                else if (op==73 || op==74 || op==75 || op==332 || op==5632 || op==5633) { /* decoration groups */ }
                else continue;
            }
            if (op==8 || op==317) continue; // OpLine and OpNoLine carry debug locations, never resource pointers
            uint32_t id=w[i+j];
            if (!valid(s,id) || !s->id[id].pointer) continue;
            uint32_t bank=s->id[id].bank;
            if ((op==OVariable && j==2) || ((op==OAccessChain || op==OInBoundsAccessChain) && (j==2 || j==3)) ||
                (op==OLoad && j==3) || (op==OName && j==1) || (op==OEntryPoint && j>=4)) continue;
            if (op==ODecorate && j==1 && l==4 && (w[i+2]==DSet || w[i+2]==DBinding)) continue;
            reject(s,bank,op==ODecorate?VK_DR_DECORATION:VK_DR_POINTER_USE);
        }
        if (op==OLoad && l>=4 && valid(s,w[i+3]) && s->id[w[i+3]].pointer) {
            Id *p=&s->id[w[i+3]]; VkDrawRecordBinding *b=&s->a.bindings[p->bank-1];
            uint32_t c=components(s,w[i+1]);
            if (l!=4 || !c || w[i+1]!=p->pointee || p->offset>UINT32_MAX-c*4) reject(s,p->bank,VK_DR_LOAD_TYPE);
            else { b->load_count++; if (p->offset+c*4>b->max_byte_end) b->max_byte_end=p->offset+c*4; }
        }
        i+=l;
    }
    for (uint32_t k=0;k<s->a.n_bindings;k++) if (!s->a.bindings[k].load_count) reject(s,k+1,VK_DR_NO_LOAD);
    return 1;
}

int vk_draw_record_analyze(const uint32_t *w,uint64_t n,VkDrawRecordAnalysis *out,char *err,size_t cap) {
    if (!out) return error(err,cap,"missing analysis output");
    memset(out,0,sizeof *out); Scan s;
    int ok=scan(&s,w,n,err,cap);
    if (ok) *out=s.a;
    free(s.id); return ok;
}

typedef struct { uint32_t type,id; uint64_t value; } Constant;
typedef struct {
    Scan *s; Buf decl,annotation,code; uint32_t next,u32,u64,boolean,physical32,physical64,pc64,pc;
    uint32_t row[VK_DRAW_RECORD_MAX_BINDINGS],member;
    Constant *constants; size_t n_constants,c_constants;
} Emit;
static uint32_t fresh(Emit *e) { return e->next++; }
static uint32_t constant(Emit *e,uint32_t type,uint64_t value) {
    for (size_t i=0;i<e->n_constants;i++) if (e->constants[i].type==type && e->constants[i].value==value) return e->constants[i].id;
    if (e->n_constants==e->c_constants) {
        size_t c=e->c_constants?e->c_constants*2:32;
        Constant *p=realloc(e->constants,c*sizeof *p);
        if (!p) { e->decl.fail=1; return 0; }
        e->constants=p; e->c_constants=c;
    }
    uint32_t id=fresh(e); e->constants[e->n_constants++]=(Constant){type,id,value};
    if (type==e->u64) I(&e->decl,OConstant,type,id,(uint32_t)value,(uint32_t)(value>>32));
    else I(&e->decl,OConstant,type,id,(uint32_t)value);
    return id;
}
static uint32_t result(Emit *e,uint32_t op,uint32_t type,uint32_t x,uint32_t y) {
    uint32_t id=fresh(e); I(&e->code,op,type,id,x,y); return id;
}
static uint32_t physical_load(Emit *e,uint32_t address,int wide) {
    uint32_t p=fresh(e),v=fresh(e);
    I(&e->code,OConvertUToPtr,wide?e->physical64:e->physical32,p,address);
    I(&e->code,OLoad,wide?e->u64:e->u32,v,p,2,wide?8:4); // MemoryAccess Aligned
    return v;
}
static void load(Emit *e,const uint32_t *w,const Id *p) {
    uint32_t pcptr=fresh(e),record=fresh(e);
    I(&e->code,OAccessChain,e->pc64,pcptr,e->pc,constant(e,e->u32,e->member));
    I(&e->code,OLoad,e->u64,record,pcptr);
    uint32_t zero=physical_load(e,record,1);
    uint64_t ro=VK_DRAW_RECORD_HEADER_BYTES+(uint64_t)e->row[p->bank-1]*VK_DRAW_RECORD_ROW_BYTES;
    uint32_t row=result(e,OIAdd,e->u64,record,constant(e,e->u64,ro));
    uint32_t base=physical_load(e,row,1);
    uint32_t range=physical_load(e,result(e,OIAdd,e->u64,row,constant(e,e->u64,8)),0);
    uint32_t range64=fresh(e); I(&e->code,OUConvert,e->u64,range64,range);
    uint32_t end=result(e,OIAdd,e->u64,base,range64);
    uint32_t row_valid=result(e,OUGreaterThanEqual,e->boolean,end,base);
    uint32_t count=components(e->s,w[1]),parts[4],type=w[1];
    uint32_t scalar=count==1?type:e->s->w[e->s->id[type].at+2];
    for (uint32_t k=0;k<count;k++) {
        uint32_t off=p->offset+k*4;
        uint32_t address=result(e,OIAdd,e->u64,base,constant(e,e->u64,off));
        uint32_t within=result(e,OUGreaterThanEqual,e->boolean,range,constant(e,e->u32,(uint64_t)off+4));
        uint32_t no_wrap=result(e,OUGreaterThanEqual,e->boolean,address,base);
        uint32_t nonzero=result(e,OINotEqual,e->boolean,base,constant(e,e->u64,0));
        uint32_t good=result(e,OLogicalAnd,e->boolean,within,no_wrap);
        good=result(e,OLogicalAnd,e->boolean,good,nonzero);
        good=result(e,OLogicalAnd,e->boolean,good,row_valid);
        uint32_t safe=fresh(e); I(&e->code,OSelect,e->u64,safe,good,address,zero);
        uint32_t bits=physical_load(e,safe,0),id=count==1?w[2]:fresh(e);
        I(&e->code,scalar==e->u32?OCopyObject:OBitcast,scalar,id,bits); parts[k]=id;
    }
    if (count>1) {
        uint32_t a[6]={type,w[2],parts[0],parts[1],parts[2],parts[3]};
        ins(&e->code,OCompositeConstruct,a,count+2);
    }
}

uint32_t *vk_draw_record_transform(const uint32_t *w,uint64_t n,const VkDrawRecordBinding *selected,
                                   uint32_t ns,uint32_t push_offset,uint64_t *out_n,char *err,size_t cap) {
    if (out_n) *out_n=0;
    if (!out_n || !selected || !ns || ns>VK_DRAW_RECORD_MAX_BINDINGS) { error(err,cap,"invalid selection"); return NULL; }
    Scan s; Emit e={0}; Buf out={0}; uint32_t *answer=NULL;
    if (!scan(&s,w,n,err,cap)) { free(s.id); return NULL; }
    e.s=&s; e.next=s.bound;
    if (push_offset!=(s.stage==0?0u:8u)) { error(err,cap,"push offset does not match shader stage"); goto done; }
    for (uint32_t i=0;i<ns;i++) {
        uint32_t k=0;
        while (k<s.a.n_bindings && (s.a.bindings[k].set!=selected[i].set || s.a.bindings[k].binding!=selected[i].binding)) k++;
        if (k==s.a.n_bindings || s.a.bindings[k].reason || s.id[s.variable[k]].selected || selected[i].row>=VK_DRAW_RECORD_MAX_BINDINGS) {
            error(err,cap,"selected binding is absent, repeated, unsupported or has an invalid row"); goto done;
        }
        for (uint32_t j=0;j<i;j++) if (selected[j].row==selected[i].row) { error(err,cap,"duplicate record row"); goto done; }
        s.id[s.variable[k]].selected=1; e.row[k]=selected[i].row;
    }
    for (uint32_t i=1;i<s.bound;i++) {
        Id *d=&s.id[i];
        if (d->pointer && d->bank) d->selected=s.id[s.variable[d->bank-1]].selected;
        if (d->op==OTypeBool) e.boolean=i;
        if (d->op==OTypeInt && w[d->at+3]==0) {
            if (w[d->at+2]==32) e.u32=i;
            else if (w[d->at+2]==64) e.u64=i;
        }
    }
    if (!e.u32) { e.u32=fresh(&e); I(&e.decl,OTypeInt,e.u32,32,0); }
    if (!e.u64) { e.u64=fresh(&e); I(&e.decl,OTypeInt,e.u64,64,0); }
    if (!e.boolean) { e.boolean=fresh(&e); I(&e.decl,OTypeBool,e.boolean); }
    for (uint32_t i=1;i<s.bound;i++) {
        const Id *d=&s.id[i];
        if (d->op==OTypePointer && d->sc==SPhysical) {
            if (d->pointee==e.u32) e.physical32=i;
            if (d->pointee==e.u64) e.physical64=i;
        }
    }
    if (!e.physical32) { e.physical32=fresh(&e); I(&e.decl,OTypePointer,e.physical32,SPhysical,e.u32); }
    if (!e.physical64) { e.physical64=fresh(&e); I(&e.decl,OTypePointer,e.physical64,SPhysical,e.u64); }
    uint32_t structure=fresh(&e),pointer=fresh(&e);
    I(&e.decl,OTypeStruct,structure,e.u64,e.u64);
    I(&e.decl,OTypePointer,pointer,SPush,structure);
    e.pc64=fresh(&e); I(&e.decl,OTypePointer,e.pc64,SPush,e.u64);
    e.pc=fresh(&e); e.member=push_offset/8;
    I(&e.annotation,ODecorate,structure,DBlock);
    I(&e.annotation,OMemberDecorate,structure,0,DOffset,0);
    I(&e.annotation,OMemberDecorate,structure,1,DOffset,8);
    // Constants discovered while rewriting functions precede this global variable in the final module.
    for (uint64_t at=s.function_at;at<n;) {
        uint32_t l=w[at]>>16,op=w[at]&65535;
        if ((op==OAccessChain || op==OInBoundsAccessChain) && valid(&s,w[at+2]) && s.id[w[at+2]].selected) { at+=l; continue; }
        if (op==OLoad && l>=4 && valid(&s,w[at+3]) && s.id[w[at+3]].selected) load(&e,w+at,&s.id[w[at+3]]);
        else put(&e.code,w+at,l);
        at+=l;
    }
    I(&e.decl,OVariable,pointer,e.pc,SPush);
    put(&out,w,5);
    int has64=0,hasphys=0,hasext=0;
    for (uint64_t at=5;at<s.function_at;) {
        uint32_t l=w[at]>>16,op=w[at]&65535;
        if (op==OCapability && l==2) { has64|=w[at+1]==CInt64; hasphys|=w[at+1]==CPhysical; }
        if (op==OExtension && l>1 && memchr(w+at+1,0,(l-1)*4) && !strcmp((const char *)(w+at+1),"SPV_KHR_physical_storage_buffer")) hasext=1;
        at+=l;
    }
    if (!has64) I(&out,OCapability,CInt64);
    if (!hasphys) I(&out,OCapability,CPhysical);
    // Original capabilities precede the inserted extension; all annotations precede original type declarations.
    int extension=0,annotations=0;
    for (uint64_t at=5;at<s.function_at;) {
        uint32_t l=w[at]>>16,op=w[at]&65535;
        if (!extension && op!=OCapability) {
            if (!hasext) {
                static const char name[]="SPV_KHR_physical_storage_buffer";
                uint32_t bytes[8]={0}; memcpy(bytes,name,sizeof name); ins(&out,OExtension,bytes,(sizeof name+3)/4);
            }
            extension=1;
        }
        if (!annotations && op>=19 && op<=39) { put(&out,e.annotation.w,e.annotation.n); annotations=1; }
        int removed=(op==OVariable && valid(&s,w[at+2]) && s.id[w[at+2]].selected) ||
                    ((op==OName || op==ODecorate) && l>=2 && valid(&s,w[at+1]) && s.id[w[at+1]].selected);
        if (op==OMemoryModel) I(&out,OMemoryModel,APhysical,1);
        else if (op==OEntryPoint) {
            uint32_t start=3;
            while (start<l && !memchr(w+at+start,0,4)) start++;
            if (start==l) { error(err,cap,"unterminated entry point name"); goto done; }
            start++;
            Buf ep={0}; put(&ep,w+at+1,start-1);
            for (uint32_t j=start;j<l;j++)
                if (!valid(&s,w[at+j]) || !s.id[w[at+j]].selected) put(&ep,w+at+j,1);
            if (w[1]>=0x00010400) put(&ep,&e.pc,1);
            if (ep.fail) out.fail=1; else ins(&out,OEntryPoint,ep.w,ep.n);
            free(ep.w);
        } else if (!removed) put(&out,w+at,l);
        at+=l;
    }
    if (!annotations) { error(err,cap,"module has no type section"); goto done; }
    put(&out,e.decl.w,e.decl.n); put(&out,e.code.w,e.code.n);
    if (out.fail || e.decl.fail || e.annotation.fail || e.code.fail) { error(err,cap,"out of memory"); goto done; }
    out.w[3]=e.next; *out_n=out.n; answer=out.w; out.w=NULL;
done:
    free(out.w); free(e.decl.w); free(e.annotation.w); free(e.code.w); free(e.constants); free(s.id);
    return answer;
}
