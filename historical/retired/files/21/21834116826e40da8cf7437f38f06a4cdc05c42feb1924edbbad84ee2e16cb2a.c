#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>

enum { GFX_RES_SSBO=1, NVN_STAGE_VS=0, NVN_STAGE_FS=1, MAX_BINDINGS=8 };
typedef enum { VK_EXEC_GRAPHICS_READY, VK_EXEC_GRAPHICS_NEEDS_ORDERED, VK_EXEC_GRAPHICS_UNAVAILABLE,
               VK_EXEC_GRAPHICS_INVALIDATED,VK_EXEC_GRAPHICS_STOPPED } VkExecGraphicsResult;
typedef enum { VK_SYNC_PROGRESS_UNAVAILABLE,VK_SYNC_PROGRESS_COMPLETE,VK_SYNC_PROGRESS_STOPPED,
               VK_SYNC_PROGRESS_STOPPED_AFTER_CUT } VkSyncProgressResult;
typedef enum { RC_REGISTRY_OK,RC_REGISTRY_STALE } RcRegistryResult;
typedef struct { uint64_t addr,size; } p_bind_buf;
typedef struct { uint32_t ptr,count,flags,guest_slot; } GfxShaderRes;
typedef struct { const GfxShaderRes *resources; int count; } GfxShader;
typedef struct { p_bind_buf ubo[8][16],ssbo[8][16]; } VkExec;
typedef struct { uint64_t address,avail; } VkMemSpan;
typedef struct { int alive; } VkMemSpanCapture;
typedef struct { uint64_t mapping; } RcInterval;
typedef struct { uint64_t scene,ordinal; } RcRegistryPosition;
typedef struct {
    VkMemSpan span;
    VkMemSpanCapture *native;
} EffectStorageCapture;
typedef struct {
    const GfxShaderRes *resource;
    VkMemSpan span;
    VkMemSpanCapture *capture;
    RcInterval *ranges;
    RcRegistryPosition read;
    uint64_t value;
    uint32_t count;
    int stage;
    p_bind_buf binding;
    EffectStorageCapture output;
} DeviceStoragePointer;
static unsigned sources,targets,copies,releases;
static int lost,output_supported=1,remap;
static const uint64_t guest_gpu_window=0x8000000000;
static int gfx_shader_resources(const GfxShader *s,int kind,const GfxShaderRes **out) {
    assert(kind==GFX_RES_SSBO);
    *out=s->resources;
    return s->count;
}
static int ssbo_slot(const GfxShaderRes *r,int stage,int *ubo) {
    assert(stage==NVN_STAGE_VS||stage==NVN_STAGE_FS);
    *ubo=0;
    return (int)r->guest_slot;
}
static int nvn_gpu_only(uint64_t address){return address>=guest_gpu_window;}
static const DeviceStoragePointer *device_storage_pointer(const DeviceStoragePointer *p,uint32_t n,int stage,const GfxShaderRes *r) {
    for (uint32_t i=0;i<n;i++) if(p[i].stage==stage&&p[i].resource==r) return &p[i];
    return NULL;
}
static int device_shader_pointers_current(const DeviceStoragePointer *pointer,uint32_t count){
    assert(pointer&&count==1&&pointer->capture&&pointer->capture->alive&&pointer->read.ordinal==8);
    return !remap;
}
static RcRegistryResult vk_mem_span_native_input(uint64_t address,uint64_t bytes,int clamp,VkMemSpan *s,VkMemSpanCapture **out) {
    assert(bytes==8&&!clamp&&!*out&&nvn_gpu_only(address));
    *s=(VkMemSpan){address,8};
    *out=malloc(sizeof **out);assert(*out);
    **out=(VkMemSpanCapture){1};sources++;
    return RC_REGISTRY_OK;
}
static void vk_mem_span_capture_release(VkMemSpanCapture **out){if(*out) {free(*out);*out=NULL;releases++;}}
static uint32_t vk_mem_span_input_intervals(const VkMemSpanCapture *c,uint64_t address,uint64_t bytes,RcInterval **out){
    assert(c&&c->alive&&nvn_gpu_only(address)&&bytes==8);
    *out=malloc(sizeof **out);assert(*out);**out=(RcInterval){address};
    return 1;
}
static VkSyncProgressResult vk_exec_read_device_pointer(VkExec *ex,uint64_t address,const VkMemSpan *span,VkMemSpanCapture *c,
    const RcInterval *ranges,uint32_t count,RcRegistryPosition read,uint64_t *out) {
    assert(ex&&span->address==address&&ranges->mapping==address&&count==1&&c->alive&&read.scene==3&&read.ordinal==8);
    copies++;
    *out=0x4000+(address-guest_gpu_window);
    return lost?VK_SYNC_PROGRESS_STOPPED_AFTER_CUT:VK_SYNC_PROGRESS_COMPLETE;
}
static int vk_exec_mirror_input_policy(const VkExec *ex,int ordered){assert(ex&&ordered==1);return 2;}
static int effect_storage_capture_span(const GfxShaderRes *r,uint64_t address,uint64_t bytes,int policy,EffectStorageCapture *out) {
    assert(r&&address>=0x4000&&!bytes&&policy==2);
    if (!output_supported) return 0;
    out->native=malloc(sizeof *out->native);assert(out->native);
    out->span=(VkMemSpan){address,32};*out->native=(VkMemSpanCapture){1};
    targets++;return 1;
}
