from pathlib import Path
p=Path('build/private-storage-spans/tests/resource_effect_storage_check.py')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('source = (ROOT / "runtime/vk_exec_draw.c").read_text()',
    '''source = (ROOT / "runtime/vk_exec_draw.c").read_text()
host_write = (ROOT / "runtime/resource_host_write.c").read_text()
slice_at = host_write.index("uint32_t resource_host_interval_slice(")
slice_end = host_write.index("\\n}", slice_at) + 2''')
a='''#include <stdio.h>
typedef struct { uint64_t buffer,offset,range; } VkDescriptorBufferInfo;
typedef struct { uint64_t buffer,offset,avail; void *pool; } VkMemSpan;
typedef struct { uint64_t addr,size; } p_bind_buf;
typedef struct { uint32_t set,binding,cbuf_slot,count,flags; } GfxShaderRes;
typedef struct { uint32_t set,binding; uint64_t addr,size,authority_size; VkDescriptorBufferInfo descriptor; VkMemSpan span; int immutable,written; } EffectStorageCapture;'''
b='''#include <stdio.h>
#include "resource_core_registry.h"
typedef struct { uint64_t buffer,offset,range; } VkDescriptorBufferInfo;
typedef struct { uint64_t buffer,offset,avail; void *pool; } VkMemSpan;
typedef struct { uint64_t addr,size; } p_bind_buf;
typedef struct { uint32_t set,binding,cbuf_slot,count,flags,ptr; } GfxShaderRes;
typedef struct {VkMemSpan span;unsigned mapping;} VkMemSpanCapture;
typedef struct {
    uint32_t set,binding;
    uint64_t addr,size,authority_size;
    VkDescriptorBufferInfo descriptor;
    VkMemSpan span;
    const GfxShaderRes *resource;
    VkMemSpanCapture *native;
    RcInterval *mapped;
    uint32_t mapped_count;
    int immutable,written,visible,recorded;
} EffectStorageCapture;'''
one(a,b)
a='''typedef struct { EffectStorageCapture *storage; uint32_t storage_count,storage_capacity; } EffectInputCapture;
typedef struct { EffectInputCapture *capture; } VkExec;'''
b='''typedef struct VkExec VkExec;
typedef struct {
    VkExec *ex;
    int stage,native_bindings,narrowed;
    EffectStorageCapture *storage;
    uint32_t storage_count,storage_capacity,native_storage;
    RcRegistryPosition read_position;
} EffectInputCapture;
struct VkExec { EffectInputCapture *capture; p_bind_buf ssbo[8][16]; };
typedef struct { unsigned opcode; void *commands; } EffectDeclaration;
static EffectDeclaration effect={2,&effect}, *effect_current=&effect;'''
one(a,b)
one('static unsigned selections,notes,writes,drops;',
'''static unsigned selections,notes,writes,drops,resolves,native_captures,native_adoptions,native_checks,failed;
static unsigned normalized_receipts,raw_receipts,legacy_receipts,opaque_receipts;
static RcRegistryPosition position={3,8};
static uint64_t expected_buffer=222;
static unsigned live_mapping=17;
static int native_supported=1;''')
one('''static int vk_mem_resolve(uint64_t addr,uint64_t bytes,VkMemSpan*sp){assert(addr==0x1000&&bytes==1);*sp=(VkMemSpan){111,32,4096,(void*)1};return 1;}''',
'''static int vk_mem_resolve(uint64_t addr,uint64_t bytes,VkMemSpan*sp){
    assert(addr==0x1000&&bytes==1);resolves++;*sp=(VkMemSpan){111,32,4096,(void*)1};return 1;
}
static int ssbo_slot(const GfxShaderRes *r,int st,int *uniform){
    assert(st==2);*uniform=0;return r->cbuf_slot==0?0:-1;
}
static RcRegistryResult vk_mem_span_native_input(uint64_t a,uint64_t size,int clamp,VkMemSpan *span,VkMemSpanCapture **p){
    assert(a==0x1000&&clamp&&!*p&&(size==43||size==48));
    if (!native_supported)return RC_REGISTRY_UNSUPPORTED;
    *span=(VkMemSpan){selected,32,size,(void*)1};
    *p=malloc(sizeof **p);assert(*p);
    **p=(VkMemSpanCapture){*span,live_mapping};
    native_captures++;
    return RC_REGISTRY_OK;
}
static uint32_t vk_mem_span_input_intervals(const VkMemSpanCapture *p,uint64_t a,uint64_t size,RcInterval **out){
    assert(p&&p->span.avail==size&&a==0x1000);
    *out=calloc(2,sizeof **out);assert(*out);
    (*out)[0]=(RcInterval){a,p->mapping,{14,256,20}};
    (*out)[1]=(RcInterval){a+20,p->mapping+1,{15,128,size-20}};
    return 2;
}
static int vk_mem_span_input_cpu_visible(const VkMemSpanCapture *p){return p->span.buffer==111;}
static int vk_mem_span_record_input(const VkMemSpanCapture *p,const VkMemSpan *span){
    assert(p&&p->span.buffer==span->buffer);native_checks++;return p->mapping==live_mapping;
}
static void vk_mem_span_capture_release(VkMemSpanCapture **p){free(*p);*p=NULL;}
static void graphics_record_input_provider(VkExec *ex,VkMemSpanCapture **p){
    assert(ex&&*p);native_adoptions++;vk_mem_span_capture_release(p);
}
static RcRegistryPosition vk_exec_resource_position(void){return position;}
static void vk_exec_required_graphics_unavailable(VkExec *ex,uint32_t opcode,const char *reason){
    assert(ex&&opcode==2&&reason);failed++;
}''')
one('''static EffectInputCapture *effect_active_capture(VkExec*ex,int stage){assert(stage==2);return ex->capture;}''',
    '''static EffectInputCapture *effect_scope_capture(VkExec*ex,int stage){assert(stage==2);return ex->capture;}''')
one('''static void note_written(VkExec*ex,uint64_t addr,uint64_t size,const VkMemSpan*sp){(void)ex;assert(addr==0x1000&&size==expected_write&&sp->buffer==selected);notes++;}
static void vk_mem_gpu_wrote_shader(const VkMemSpan*sp,uint64_t size){assert(sp->buffer==selected&&size==expected_write);writes++;}''',
'''static void note_written(VkExec*ex,uint64_t addr,uint64_t size,const VkMemSpan*sp){(void)ex;assert(addr==0x1000&&size==expected_write&&sp->buffer==expected_buffer);notes++;}
static void note_buffer_written(VkExec*ex,uint64_t addr,uint64_t size,const VkMemSpan*sp,int visible,
                                const RcInterval *mapped,uint32_t count){
    assert(mapped&&count==2&&mapped[0].range.backing==14&&mapped[0].mapping==17&&mapped[1].mapping==18);
    assert(!visible);
    note_written(ex,addr,size,sp);
}
static void vk_mem_gpu_wrote_shader(const VkMemSpan*sp,uint64_t size){assert(sp->buffer==expected_buffer&&size==expected_write);writes++;}''')
one('''static void vk_usnap_drop(uint64_t addr,uint64_t size){assert(addr==0x1000&&size==expected_write);drops++;}
\'\'\'''' ,
'''static void vk_usnap_drop(uint64_t addr,uint64_t size){assert(addr==0x1000&&size==expected_write);drops++;}
static void effect_declare_host(EffectDeclaration *d,const VkMemSpan *span,uint64_t a,uint64_t n,
                                uint64_t write,uint64_t size,RcRegistryWriterKind kind){
    (void)d;(void)span;(void)a;(void)n;(void)write;(void)size;(void)kind;legacy_receipts++;
}
static int resource_effects_add(void *commands,RcSourceRange written,RcSourceRange descriptor,RcRegistryWriterKind kind){
    assert(commands==&effect&&kind==RC_REGISTRY_BUFFER&&written.backing==1&&descriptor.backing==1);
    assert(descriptor.offset==0x1000&&descriptor.size==48&&written.size<=48);
    raw_receipts++;return 1;
}
static void resource_effects_empty(void *commands,RcSourceRange descriptor){
    assert(commands==&effect&&descriptor.backing==1&&descriptor.offset==0x1000&&descriptor.size==48);raw_receipts++;
}
static RcRegistryResult resource_effects_add_intervals(void *commands,const RcInterval *written,uint32_t n,
                              const RcInterval *descriptor,uint32_t count,RcRegistryWriterKind kind){
    assert(commands==&effect&&kind==RC_REGISTRY_BUFFER&&descriptor&&count==2);
    assert(descriptor[0].mapping==17&&descriptor[0].range.backing==14&&descriptor[1].range.backing==15);
    if(n){
        assert(n==2&&written[0].mapping==17&&written[1].mapping==18);
        assert(written[0].range.size+written[1].range.size==expected_write);
    }
    normalized_receipts++;return RC_REGISTRY_OK;
}
static RcRegistryResult resource_effects_opaque_intervals(void *commands,RcRegistryWrite *out){
    assert(commands==&effect&&!out);opaque_receipts++;return RC_REGISTRY_OK;
}
static RcRegistry *rc_registry_runtime(void){return NULL;}
static void rc_registry_fail_closed(RcRegistry *registry){(void)registry;abort();}
\'\'\'''' )
one('''body = "\\n".join(extract(name) for name in (
    "effect_storage_find", "effect_storage_bind", "effect_storage_descriptor",
    "effect_storage_whole", "effect_output_ranges_valid"))''',
'''body = host_write[slice_at:slice_end] + "\\n" + "\\n".join(extract(name) for name in (
    "effect_storage_find", "effect_storage_fixed", "effect_storage_new", "effect_storage_native",
    "effect_storage_bind", "effect_storage_descriptor", "effect_storage_whole", "effect_output_ranges_valid",
    "effect_declare_storage_host", "effect_declare_storage_output"))''')
one(''' EffectInputCapture c={0};VkExec ex={&c};GfxShaderRes r={0,3,0,1,1};''',
    ''' EffectInputCapture c={.narrowed=1,.stage=2};VkExec ex={.capture=&c};
 GfxShaderRes r={.binding=3,.count=1,.flags=1};c.ex=&ex;''')
one(''' GfxShaderRes gpa={0,4,VK_GPA_CB_SLOT,1,1};assert(!effect_storage_bind(&c,&gpa));''',
    ''' GfxShaderRes gpa={.binding=4,.cbuf_slot=VK_GPA_CB_SLOT,.count=1,.flags=1};assert(!effect_storage_bind(&c,&gpa));''')
one(''' free(c.storage);c=(EffectInputCapture){0};selected=111;''',
    ''' free(c.storage);c=(EffectInputCapture){.stage=2,.ex=&ex};selected=111;''')
one(''' free(c.storage);
 puts("effect storage: selected mirror/import preserved in exact descriptor and write-completion span");''',
''' free(c.storage);
 c=(EffectInputCapture){.stage=2,.native_bindings=1,.ex=&ex,.read_position=position};
 ex.ssbo[2][0]=(p_bind_buf){0x1003,40};
 selected=222;expected_buffer=222;expected_write=48;
 unsigned old_resolves=resolves;
 v=effect_storage_bind(&c,&r);
 assert(v&&v->native&&c.native_storage==1&&v->descriptor.buffer==222&&v->descriptor.range==43);
 assert(v->authority_size==48&&v->mapped_count==2&&native_captures==1&&resolves==old_resolves);
 effect_declare_storage_output(&effect,v,0,0);
 effect_declare_storage_output(&effect,v,0x1000,48);
 assert(raw_receipts==2&&normalized_receipts==2&&!legacy_receipts&&!opaque_receipts);
 selected=333; // A second VA lookup and ordinary mirror selection would now give the wrong provider.
 assert(effect_storage_descriptor(&ex,2,&r,1,&actual)&&actual.buffer==222&&actual.range==43);
 assert(native_adoptions==1&&native_checks==1&&!v->native&&resolves==old_resolves);
 assert(effect_storage_descriptor(&ex,2,&r,1,&actual)&&native_checks==1&&native_adoptions==1);
 unsigned old_notes=notes;
 RcInterval *mapping=v->mapped;
 ++position.ordinal;
 assert(effect_storage_descriptor(&ex,2,&r,1,&actual)&&!actual.buffer&&failed==1&&notes==old_notes);
 position=c.read_position;
 free(mapping);free(c.storage);

 c=(EffectInputCapture){.stage=2,.native_bindings=1,.ex=&ex,.read_position=position};
 GfxShaderRes read={.binding=5,.count=1};
 v=effect_storage_native(&c,&read);
 assert(v&&v->authority_size==43&&v->descriptor.range==43&&v->mapped_count==2);
 assert(effect_storage_descriptor(&ex,2,&read,0,&actual)&&actual.buffer==333&&notes==old_notes);
 assert(native_adoptions==2&&resolves==old_resolves);
 free(v->mapped);free(c.storage);
 c=(EffectInputCapture){.stage=2,.native_bindings=1,.ex=&ex,.read_position=position};
 v=effect_storage_native(&c,&r);assert(v);
 live_mapping++;
 assert(effect_storage_descriptor(&ex,2,&r,1,&actual)&&!actual.buffer&&failed==2&&notes==old_notes);
 assert(native_adoptions==2&&resolves==old_resolves&&v->native);
 vk_mem_span_capture_release(&v->native);
 free(v->mapped);free(c.storage);
 c=(EffectInputCapture){.stage=2,.native_bindings=1,.ex=&ex,.read_position=position};
 r.ptr=1;assert(!effect_storage_native(&c,&r));
 r.ptr=0;ex.ssbo[2][0].size=0;assert(!effect_storage_native(&c,&r));
 ex.ssbo[2][0].size=40;native_supported=0;assert(!effect_storage_native(&c,&r));
 assert(!c.storage&&resolves==old_resolves);
 puts("effect storage: exact native descriptor, finite robust output and actual mapping, read-only and legacy paths passed");''')
one('''                    "-fsanitize=undefined", "-fsanitize-trap=all", str(path), "-o", str(exe)],''',
    '''                    "-fsanitize=undefined", "-fsanitize-trap=all", "-I" + str(ROOT / "runtime"), str(path), "-o", str(exe)],''')
p.write_text(s)
