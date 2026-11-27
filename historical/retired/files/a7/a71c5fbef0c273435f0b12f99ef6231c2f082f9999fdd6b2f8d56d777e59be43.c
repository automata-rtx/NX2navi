#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { MAX_BINDINGS=8, MAX_DESC=8, OP_DISPATCH=1, OP_DISPATCH_IND, NVN_STAGE_CS=5,
       GFX_STAGE_CS=5, GFX_RES_SSBO=1, GFX_RES_IMG=2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER=7,
       VK_DESCRIPTOR_TYPE_STORAGE_IMAGE=3, VK_IMAGE_LAYOUT_GENERAL=1, VK_GPA_CB_SLOT=64,
       RC_EFFECT_WRITES_BUFFER=1, RC_EFFECT_WRITES_IMAGE=2, RC_EFFECT_WRITES_GPA=4,
       RC_REGISTRY_BUFFER=0, RC_REGISTRY_IMAGE=1, RC_REGISTRY_OK=0 };
#define VK_WHOLE_SIZE UINT64_MAX
#define NVN_HANDLE_TEX(h) (h)
typedef unsigned RcRegistryWriterKind;
typedef int RcRegistryResult;
typedef uintptr_t VkImage, VkBuffer, VkImageView;
typedef struct { uint64_t address; struct {uint64_t size;} range; } RcInterval;
typedef struct { uint64_t scene,ordinal; } Position;
typedef struct { VkBuffer buffer; uint64_t offset,range; } VkDescriptorBufferInfo;
typedef struct { VkImageView imageView; int imageLayout; } ImageDescriptor;
typedef struct { VkDescriptorBufferInfo buffer; ImageDescriptor image; } VkDescSlot;
typedef struct { uint64_t addr,size; } VkGpaEffectRange;
typedef struct { uint64_t bytes; } VkGpaNativeRange,VkGpaNativeFootprint;
typedef struct { VkBuffer buffer; uint64_t offset; } Span;
typedef struct { uint64_t authority_size,addr; int written; VkDescriptorBufferInfo descriptor; Span span; } EffectStorageCapture;
typedef struct { unsigned writes; int inventory; } GfxShader;
typedef struct { const GfxShader *shader; int narrowed; } EffectInputCapture;
typedef struct { int flags,pool,cbuf_slot,slot; } GfxShaderRes;
typedef struct { const GfxShaderRes *res; unsigned count,kind,stage,type,set,binding; } VkPipeBinding;
typedef struct { unsigned pool,n_bindings; const VkPipeBinding *bindings; } VkPipeInfo;
typedef struct { int written; struct { VkImage image; uint64_t addr; } image; uint64_t size; ImageDescriptor descriptor; } EffectImageCapture;
typedef struct { unsigned untracked,mixed,emissions; struct {uint64_t part,command;} recording; uint64_t epoch; } ResourceNativeEmission;
typedef struct { VkImage bind_images[MAX_DESC]; VkDescSlot bind_d[MAX_DESC]; } DrawCtx;
typedef struct { uintptr_t cb; int in_pass; DrawCtx *dc; uint64_t img[8][32]; } VkExec;
typedef struct {
    uint64_t physical_writer_part,program_serial,gpa_binding_part;
    unsigned gpa_count,opcode,physical_buffer_members,physical_image_members;
    int companion_writes,gpa_unknown,gpa_recorded,fallback;
    const GfxShader *shader[8];
    VkDescriptorBufferInfo gpa_binding_descriptor;
    const VkGpaNativeFootprint *physical_writes;
    const VkGpaEffectRange *gpa_effects;
    Position position;
    void *gpa,*commands;
} EffectDeclaration;
typedef struct {
    void *owner;
    int (*disjoint)(void);
    void (*release)(void);
    unsigned (*count)(const VkGpaNativeFootprint *);
    int (*range)(void);
} RcRegistryPhysicalWriter;

static EffectDeclaration *effect_current;
static VkGpaNativeFootprint footprint;
static const EffectImageCapture image_capture={1,{8,0x1000},32,{11,VK_IMAGE_LAYOUT_GENERAL}};
static unsigned physical_valid=1, claims_valid=1, accepted;
static int rt_knob(const char *name,const char *setting) {(void)name;(void)setting;return 0;}
static int frame_step_world_us(void) {return 0;}
static void rt_log(const char *fmt,...) {(void)fmt;}
static int resource_effects_is_opaque(void *e) {return e!=NULL;}
static unsigned gfx_shader_guest_writes(const GfxShader *s) {return s->writes;}
static int gfx_shader_write_inventory_complete(const GfxShader *s) {return s->inventory;}
static ResourceNativeEmission resource_effects_native_emission(void *commands) {
    (void)commands;
    return (ResourceNativeEmission){.emissions=1,.recording={4,7},.epoch=1};
}
static uint64_t vk_sync_graphics_queue_epoch(void) {return 1;}
static const VkGpaNativeFootprint *vk_gpa_write_footprint(void *gpa) {(void)gpa;return NULL;}
static EffectInputCapture *effect_capture_for_shader(VkExec *ex,int stage) {(void)ex;(void)stage;return NULL;}
static EffectStorageCapture *effect_storage_find(EffectInputCapture *c,unsigned s,unsigned b) {(void)c;(void)s;(void)b;return NULL;}
static int effect_storage_whole(EffectStorageCapture *c,uint64_t *n) {(void)c;(void)n;return 0;}
static int vk_mem_physical_shader_buffer_write(const Span *s,uint64_t n,VkGpaNativeRange *r,unsigned *a) {
    (void)s;(void)n;(void)r;(void)a;return 0;
}
static const EffectImageCapture *effect_image_capture(const GfxShaderRes *r,uint64_t handle) {
    (void)r;
    return handle==15 ? &image_capture : NULL;
}
static int vk_native_physical_image_write(VkImage image,VkGpaNativeRange *range) {
    if (!physical_valid || image!=8) return 0;
    range->bytes=32;
    return 1;
}
static int resource_effects_match_reflected_writes(int (*match)(const void *,RcRegistryWriterKind,RcInterval,uint64_t),
                                                    const void *members) {
    return claims_valid && match(members,RC_REGISTRY_IMAGE,(RcInterval){0x1000,{32}},8);
}
static const VkGpaNativeFootprint *vk_gpa_footprint_union(const VkGpaNativeFootprint *base,const VkGpaNativeRange *r,unsigned n) {
    assert(!base && n==1 && r[0].bytes==32);
    return &footprint;
}
static int gpa_effect_disjoint(void) {return 0;}
static void gpa_effect_proof_release(void) {}
static unsigned gpa_effect_proof_count(const VkGpaNativeFootprint *f) {return f==&footprint;}
static int gpa_effect_proof_range(void) {return 0;}
static unsigned vk_gpa_footprint_count(const VkGpaNativeFootprint *f) {return f==&footprint;}
static RcRegistryResult resource_effects_attach_reflected_physical(RcRegistryPhysicalWriter write) {
    assert(write.owner==&footprint);
    ++accepted;
    return RC_REGISTRY_OK;
}
#include "vk_native_writer_set.inc"

int main(void) {
    GfxShader image={RC_EFFECT_WRITES_IMAGE,1};
    GfxShaderRes resource={.flags=4,.slot=3};
    VkPipeBinding binding={&resource,1,GFX_RES_IMG,GFX_STAGE_CS,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,0,2};
    VkPipeInfo pipe={0,1,&binding};
    DrawCtx dc={0};
    dc.bind_images[0]=8;
    dc.bind_d[0].image=(ImageDescriptor){11,VK_IMAGE_LAYOUT_GENERAL};
    VkExec ex={.cb=7,.dc=&dc};
    ex.img[NVN_STAGE_CS][3]=15;
    EffectDeclaration d={.opcode=OP_DISPATCH,.companion_writes=1,.commands=&d};
    effect_current=&d;
    d.shader[NVN_STAGE_CS]=&image;

    physical_writer_dispatch_issued(&ex,&pipe,&image,0,NULL);
    assert(d.physical_writes==&footprint && d.physical_image_members==1 && d.physical_buffer_members==0);
    assert(attach_reflected_writer_scope(&d) && !d.physical_writes && accepted==1);
    physical_writer_dispatch_issued(&ex,&pipe,&image,1,NULL);
    assert(!d.physical_writes);
    d.shader[NVN_STAGE_CS]=NULL;
    physical_writer_dispatch_issued(&ex,&pipe,&image,0,NULL);
    assert(!d.physical_writes);
    d.shader[NVN_STAGE_CS]=&image;
    claims_valid=0;
    physical_writer_dispatch_issued(&ex,&pipe,&image,0,NULL);
    assert(!d.physical_writes);
    claims_valid=1;
    physical_valid=0;
    physical_writer_dispatch_issued(&ex,&pipe,&image,0,NULL);
    assert(!d.physical_writes);
    physical_valid=1;
    dc.bind_d[0].image.imageView=12;
    physical_writer_dispatch_issued(&ex,&pipe,&image,0,NULL);
    assert(!d.physical_writes && accepted==1);
    puts("production scope selector accepts complete image-only footprint and rejects helpers, shader, claims, placement and descriptor mismatches");
}
