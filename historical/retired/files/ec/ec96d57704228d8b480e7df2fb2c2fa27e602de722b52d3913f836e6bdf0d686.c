#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>

enum { GFX_RES_SSBO=1, NVN_STAGE_VS=0, NVN_STAGE_FS=1, NVN_STAGE_CS=5, NVN_STAGE_TASK=6, NVN_STAGE_MESH=7, MAX_BINDINGS=8 };
typedef enum { VK_EXEC_GRAPHICS_READY, VK_EXEC_GRAPHICS_NEEDS_ORDERED, VK_EXEC_GRAPHICS_UNAVAILABLE,
               VK_EXEC_GRAPHICS_INVALIDATED,VK_EXEC_GRAPHICS_STOPPED } VkExecGraphicsResult;
typedef enum { VK_SYNC_PROGRESS_UNAVAILABLE,VK_SYNC_PROGRESS_COMPLETE,VK_SYNC_PROGRESS_STOPPED,
               VK_SYNC_PROGRESS_STOPPED_AFTER_CUT } VkSyncProgressResult;
typedef enum { RC_REGISTRY_OK,RC_REGISTRY_STALE } RcRegistryResult;
typedef struct { uint64_t addr,size; } p_bind_buf;
typedef struct { uint32_t ptr,count,flags,guest_slot; } GfxShaderRes;
typedef struct { const GfxShaderRes *resources; int count, writes, complete; } GfxShader;
typedef struct { p_bind_buf ubo[8][16],ssbo[8][16]; unsigned cb; } VkExec;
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
    int prepared;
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
    assert(stage>=0&&stage<8);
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

typedef enum {
    DEVICE_POINTER_COMPUTE,
    DEVICE_POINTER_GRAPHICS,
    DEVICE_POINTER_TRANSFORM_READONLY,
    DEVICE_POINTER_PHASE_DEPENDENT,
} DevicePointerMode;

static VkExecGraphicsResult device_shader_pointers_prepare(VkExec *ex, const GfxShader *shader, int stage,
    RcRegistryPosition read, DeviceStoragePointer **sources, uint32_t *used, int ordered, DevicePointerMode mode) {
    if (!shader) return VK_EXEC_GRAPHICS_READY;
    int required_target = mode != DEVICE_POINTER_COMPUTE;
    const GfxShaderRes *resources;
    int count = gfx_shader_resources(shader, GFX_RES_SSBO, &resources);
    for (int i = 0; i < count; i++) {
        const GfxShaderRes *r = &resources[i];
        if (!r->ptr) continue;
        int ubo;
        int slot = ssbo_slot(r, stage, &ubo);
        if (slot < 0 || slot >= 16) continue; // A derived base has its own input preparation.
        const p_bind_buf *bound = ubo ? &ex->ubo[stage][slot] : &ex->ssbo[stage][slot];
        uint64_t offset = r->ptr - 1u, size = sizeof(uint64_t);
        if (!bound->addr || (bound->size && (offset > bound->size || size > bound->size - offset)) ||
            offset + size > UINT64_MAX - bound->addr || !nvn_gpu_only(bound->addr + offset)) continue;
        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        if (mode == DEVICE_POINTER_PHASE_DEPENDENT ||
            (mode == DEVICE_POINTER_TRANSFORM_READONLY && (r->flags & 1)) || (required_target && r->count > 1))
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        const DeviceStoragePointer *already = device_storage_pointer(*sources, *used, stage, r);
        if (already) {
            if (already->binding.addr != bound->addr || already->binding.size != bound->size ||
                !device_shader_pointers_current(already, 1)) return VK_EXEC_GRAPHICS_INVALIDATED;
            continue;
        }
        if (*used >= MAX_BINDINGS) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        DeviceStoragePointer *more = realloc(*sources, ((size_t)*used + 1) * sizeof *more);
        if (!more) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        *sources = more;
        uint64_t address = bound->addr + offset;
        DeviceStoragePointer pointer = {.resource=r,.read=read,.stage=stage,.binding=*bound};
        if (vk_mem_span_native_input(address, size, 0, &pointer.span, &pointer.capture) != RC_REGISTRY_OK)
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        pointer.count = vk_mem_span_input_intervals(pointer.capture, address, size, &pointer.ranges);
        if (required_target && pointer.count) {
            // The selected graphics table joins the same native input batch as finite descriptor words.
            (*sources)[(*used)++] = pointer;
            continue;
        }
        VkSyncProgressResult staged = pointer.count ?
            vk_exec_read_device_pointer(ex, address, &pointer.span, pointer.capture, pointer.ranges, pointer.count,
                                        pointer.read, &pointer.value) :
            VK_SYNC_PROGRESS_UNAVAILABLE;
        if (staged != VK_SYNC_PROGRESS_COMPLETE) {
            vk_mem_span_capture_release(&pointer.capture);
            free(pointer.ranges);
            if (staged == VK_SYNC_PROGRESS_STOPPED || staged == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT)
                return VK_EXEC_GRAPHICS_STOPPED;
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
        // A retained table value locates the descriptor. Bound its actual native storage before declaring a writer.
        // The decoded pointer carries no guest length: use the same maximum and available range as normal binding.
        if (pointer.value && r->count <= 1 && (r->flags & 1))
            effect_storage_capture_span(r, pointer.value, 0, vk_exec_mirror_input_policy(ex, 1), &pointer.output);
        pointer.prepared = 1;
        (*sources)[(*used)++] = pointer;
    }
    return VK_EXEC_GRAPHICS_READY;
}


typedef struct {const GfxShader *shader;} MfbPhaseUse;
typedef struct { MfbPhaseUse task,mesh; const GfxShader *ts,*ms; unsigned selected_cb; } MfbDraw;
typedef struct {
    MfbDraw *fallback;
    const GfxShader *pointer_shaders[8];
    DeviceStoragePointer *pointer_sources;
    uint32_t pointer_count;
    RcRegistryPosition read_position;
    struct {const GfxShader *fs;} state;
} VkExecGraphicsDraw;
static void release(DeviceStoragePointer **p,uint32_t *count){
    for (uint32_t i=0;i<*count;i++){
        vk_mem_span_capture_release(&(*p)[i].capture);
        vk_mem_span_capture_release(&(*p)[i].output.native);
        free((*p)[i].ranges);
    }
    free(*p);*p=NULL;*count=0;
}
static void graphics_select_pointer_shaders(VkExecGraphicsDraw *draw,const GfxShader *const selected[8]){
    for(int i=0;i<8;i++) draw->pointer_shaders[i]=selected[i];
}
static VkExecGraphicsResult graphics_required_device_inputs(VkExec *ex,VkExecGraphicsDraw *draw){
    assert(ex&&draw->pointer_count==2&&draw->pointer_sources[0].stage==NVN_STAGE_TASK&&
           draw->pointer_sources[1].stage==NVN_STAGE_MESH&&!draw->pointer_sources[0].prepared&&
           !draw->pointer_sources[1].prepared);
    ex->cb=48;return VK_EXEC_GRAPHICS_READY;
}
static int gfx_shader_guest_writes(const GfxShader *s){return s->writes;}
static int gfx_shader_write_inventory_complete(const GfxShader *s){return s->complete;}
static VkExecGraphicsResult mfb_device_pointers_prepare(VkExec *ex, VkExecGraphicsDraw *draw, int early_final) {
    MfbDraw *mfb = draw->fallback;
    const GfxShader *selected[8] = {
        [NVN_STAGE_TASK]=mfb->task.shader, [NVN_STAGE_MESH]=mfb->mesh.shader,
        [NVN_STAGE_FS]=early_final ? draw->state.fs : NULL,
    };
    graphics_select_pointer_shaders(draw, selected);
    const int stages[] = {NVN_STAGE_TASK, NVN_STAGE_MESH, NVN_STAGE_FS};
    const GfxShader *authored[] = {mfb->ts, mfb->ms, selected[NVN_STAGE_FS]};
    int earlier_writer = 0;
    for (uint32_t i = 0; i < sizeof stages / sizeof stages[0]; i++) {
        int stage = stages[i];
        const GfxShader *shader = selected[stage];
        DevicePointerMode mode = earlier_writer ? DEVICE_POINTER_PHASE_DEPENDENT : DEVICE_POINTER_TRANSFORM_READONLY;
        VkExecGraphicsResult result = device_shader_pointers_prepare(ex, shader, stage, draw->read_position,
            &draw->pointer_sources, &draw->pointer_count, 1, mode);
        if (result != VK_EXEC_GRAPHICS_READY) return result;
        if (authored[i] && (gfx_shader_guest_writes(authored[i]) ||
            !gfx_shader_write_inventory_complete(authored[i]))) earlier_writer = 1;
    }
    VkExecGraphicsResult ready = graphics_required_device_inputs(ex, draw);
    if (ready == VK_EXEC_GRAPHICS_READY) mfb->selected_cb = ex->cb;
    return ready;
}


int main(void) {
    VkExec ex={0};
    const GfxShaderRes src={1,1,0,3}, sink={9,1,1,3};
    GfxShader task={&src,1,0,1},mesh={&src,1,0,1},output={&sink,1,1,1};
    RcRegistryPosition read={3,8};
    DeviceStoragePointer *inputs=NULL;
    uint32_t count=0;
    ex.ssbo[NVN_STAGE_VS][3]=(p_bind_buf){guest_gpu_window+0x100,16};
    ex.ssbo[NVN_STAGE_FS][3]=(p_bind_buf){guest_gpu_window+0x200,24};
    ex.ssbo[NVN_STAGE_TASK][3]=(p_bind_buf){guest_gpu_window+0x300,16};
    ex.ssbo[NVN_STAGE_MESH][3]=(p_bind_buf){guest_gpu_window+0x400,16};
    assert(device_shader_pointers_prepare(&ex,&task,NVN_STAGE_VS,read,&inputs,&count,0,DEVICE_POINTER_GRAPHICS)==VK_EXEC_GRAPHICS_NEEDS_ORDERED);
    assert(!inputs&&!count&&!sources&&!copies);
    assert(device_shader_pointers_prepare(&ex,&task,NVN_STAGE_VS,read,&inputs,&count,1,DEVICE_POINTER_GRAPHICS)==VK_EXEC_GRAPHICS_READY);
    assert(count==1&&sources==1&&!copies&&!inputs[0].prepared);
    assert(device_shader_pointers_prepare(&ex,&task,NVN_STAGE_VS,read,&inputs,&count,1,DEVICE_POINTER_GRAPHICS)==VK_EXEC_GRAPHICS_READY);
    ex.ssbo[NVN_STAGE_VS][3].addr+=16;
    assert(device_shader_pointers_prepare(&ex,&task,NVN_STAGE_VS,read,&inputs,&count,1,DEVICE_POINTER_GRAPHICS)==VK_EXEC_GRAPHICS_INVALIDATED);
    assert(!copies);release(&inputs,&count);

    MfbDraw phases={.task={&task},.mesh={&mesh},.ts=&task,.ms=&mesh};
    VkExecGraphicsDraw draw={.fallback=&phases,.read_position=read};
    assert(mfb_device_pointers_prepare(&ex,&draw,0)==VK_EXEC_GRAPHICS_READY&&phases.selected_cb==48);
    release(&draw.pointer_sources,&draw.pointer_count);
    task.writes=1;phases.selected_cb=10;
    assert(mfb_device_pointers_prepare(&ex,&draw,0)==VK_EXEC_GRAPHICS_UNAVAILABLE);
    assert(draw.pointer_count==1 && phases.selected_cb==10 && !copies);
    release(&draw.pointer_sources,&draw.pointer_count);
    task.writes=0;task.complete=0;
    assert(mfb_device_pointers_prepare(&ex,&draw,0)==VK_EXEC_GRAPHICS_UNAVAILABLE);
    assert(draw.pointer_count==1&& !copies);
    release(&draw.pointer_sources,&draw.pointer_count);
    task.complete=1;phases.task.shader=&output;
    assert(mfb_device_pointers_prepare(&ex,&draw,0)==VK_EXEC_GRAPHICS_UNAVAILABLE);
    assert(!draw.pointer_count&&!copies);
    phases.task.shader=&task;
    lost=1;
    assert(device_shader_pointers_prepare(&ex,&output,NVN_STAGE_FS,read,&inputs,&count,1,DEVICE_POINTER_COMPUTE)==VK_EXEC_GRAPHICS_STOPPED);
    assert(!count&&copies==1);release(&inputs,&count);
    lost=0;
    assert(device_shader_pointers_prepare(&ex,&output,NVN_STAGE_FS,read,&inputs,&count,1,DEVICE_POINTER_COMPUTE)==VK_EXEC_GRAPHICS_READY);
    assert(count==1&&inputs[0].prepared&&inputs[0].output.native&&targets==1&&copies==2);
    release(&inputs,&count);
    assert(releases==sources+targets);
    puts("graphics/MFB pointer preparation: selected stages, before-effects batch, unknown/producing predecessor refusal, native stop and ordinary compute passed");
}
