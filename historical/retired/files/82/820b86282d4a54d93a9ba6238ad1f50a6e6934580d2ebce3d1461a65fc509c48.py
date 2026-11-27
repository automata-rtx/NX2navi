from pathlib import Path
import difflib
base=Path('build/private-native-storage-pointer');patch=[]
def once(s,a,b):
 assert s.count(a)==1,(s.count(a),a[:140]);return s.replace(a,b,1)
def draw(s):
 idx=s.index('typedef struct {\n    VkExec *ex;\n    const GfxShader *shader;')
 s=s[:idx]+'''typedef struct {
    const GfxShaderRes *resource;
    VkMemSpan span;
    VkMemSpanCapture *capture;
    RcInterval *ranges;
    RcRegistryPosition read;
    uint64_t value;
    uint32_t count;
    int stage;
} DeviceStoragePointer;

'''+s[idx:]
 s=once(s,'''    uint32_t storage_count,storage_capacity,native_storage;
    RcRegistryPosition read_position;''','''    uint32_t storage_count,storage_capacity,native_storage;
    const DeviceStoragePointer *pointer_sources;
    uint32_t pointer_count;
    RcRegistryPosition read_position;''')
 s=once(s,'''struct VkExecDispatchImages {
    EffectImageCapture *images;
    uint32_t count;
    VkTextureWritePlan write_plan;
};''','''struct VkExecDispatchImages {
    EffectImageCapture *images;
    uint32_t count;
    VkTextureWritePlan write_plan;
    DeviceStoragePointer *pointer_sources;
    uint32_t pointer_count;
};''')
 s=once(s,'''    VkTextureWritePlan write_plan;
    uint32_t image_count;''','''    VkTextureWritePlan write_plan;
    DeviceStoragePointer *pointer_sources;
    uint32_t pointer_count;
    uint32_t image_count;''')
 a='// The address of a storage resource read through a pointer table (GfxShaderRes.ptr):'
 i=s.index(a)
 s=s[:i]+'''static const DeviceStoragePointer *device_storage_pointer(const DeviceStoragePointer *sources, uint32_t count,
                                                          int stage, const GfxShaderRes *resource) {
    for (uint32_t i = 0; i < count; i++)
        if (sources[i].stage == stage && sources[i].resource == resource) return &sources[i];
    return NULL;
}

static int device_storage_pointer_current(const DeviceStoragePointer *pointer) {
    return !rc_registry_position_compare(pointer->read, vk_exec_resource_position()) &&
        vk_mem_span_capture_current(pointer->capture, &pointer->span) &&
        rc_registry_read_device_buffer_at(rc_registry_runtime(), pointer->ranges, pointer->count, pointer->read) == RC_REGISTRY_OK;
}

static void device_storage_pointers_free(DeviceStoragePointer *sources, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        vk_mem_span_capture_release(&sources[i].capture);
        free(sources[i].ranges);
    }
    free(sources);
}

'''+s[i:]
 s=once(s,'''static int ptr_addr_checked(const VkExec *ex, int st, const GfxShaderRes *r, uint64_t *out) {
    p_bind_buf tmp;''','''static int ptr_addr_checked(const VkExec *ex, int st, const GfxShaderRes *r, uint64_t *out) {
    const EffectDeclaration *effect = effect_current;
    const DeviceStoragePointer *pointer = effect ?
        device_storage_pointer(effect->pointer_sources, effect->pointer_count, st, r) : NULL;
    if (pointer) {
        if (!device_storage_pointer_current(pointer)) return 0;
        *out = pointer->value;
        return 1;
    }
    p_bind_buf tmp;''')
 s=once(s,'''static int effect_binding_address(EffectInputCapture *c,const GfxShaderRes *r,p_bind_buf *out,int *uniform_source) {
    int ubo=0''','''static int effect_binding_address(EffectInputCapture *c,const GfxShaderRes *r,p_bind_buf *out,int *uniform_source) {
    const DeviceStoragePointer *pointer = device_storage_pointer(c->pointer_sources, c->pointer_count, c->stage, r);
    if (pointer) {
        *out = (p_bind_buf){.addr = pointer->value};
        *uniform_source = 0;
        return out->addr && device_storage_pointer_current(pointer);
    }
    int ubo=0''')
 s=once(s,'''    if (exact) {
        if (v->resource != r || v->written != !!written ||''','''    if (exact) {
        const DeviceStoragePointer *pointer = device_storage_pointer(c->pointer_sources, c->pointer_count, st, r);
        if ((pointer && !device_storage_pointer_current(pointer)) ||
            v->resource != r || v->written != !!written ||''')
 # Exact narrowed shadow is the same scalar source as the native actual bind.
 s=once(s,'''    } else {
        *out = v->descriptor;
    }
    if (written) {''','''    } else {
        const DeviceStoragePointer *pointer = device_storage_pointer(c->pointer_sources, c->pointer_count, st, r);
        if (pointer && !device_storage_pointer_current(pointer)) {
            vk_exec_required_graphics_unavailable(ex, effect_current->opcode, "retained device pointer table changed");
            *out = (VkDescriptorBufferInfo){0};
            return 1;
        }
        *out = v->descriptor;
    }
    if (written) {''')
 a='VkExecGraphicsResult vk_exec_dispatch_prepare_native_inputs(VkExec *ex, VkExecDispatch *dispatch,'
 idx=s.index(a)
 s=s[:idx]+'''static VkExecGraphicsResult dispatch_device_pointers_prepare(VkExec *ex, VkExecDispatch *dispatch) {
    VkExecDispatchImages *receipt = dispatch->selection;
    const GfxShaderRes *resources;
    int count = gfx_shader_resources(dispatch->shader, GFX_RES_SSBO, &resources);
    for (int i = 0; i < count; i++) {
        const GfxShaderRes *r = &resources[i];
        if (!r->ptr) continue;
        int ubo;
        int slot = ssbo_slot(r, NVN_STAGE_CS, &ubo);
        if (slot < 0 || slot >= 16) continue; // A derived base has its own input preparation.
        const p_bind_buf *bound = ubo ? &ex->ubo[NVN_STAGE_CS][slot] : &ex->ssbo[NVN_STAGE_CS][slot];
        uint64_t offset = r->ptr - 1u, size = sizeof(uint64_t);
        if (!bound->addr || (bound->size && (offset > bound->size || size > bound->size - offset)) ||
            offset + size > UINT64_MAX - bound->addr || !nvn_gpu_only(bound->addr + offset)) continue;
        const DeviceStoragePointer *already = device_storage_pointer(receipt->pointer_sources, receipt->pointer_count,
                                                                    NVN_STAGE_CS, r);
        if (already) {
            if (!device_storage_pointer_current(already)) return VK_EXEC_GRAPHICS_INVALIDATED;
            continue;
        }
        if (!receipt->pointer_sources) {
            receipt->pointer_sources = calloc((size_t)count, sizeof *receipt->pointer_sources);
            if (!receipt->pointer_sources) return VK_EXEC_GRAPHICS_UNAVAILABLE;
        }
        uint64_t address = bound->addr + offset;
        DeviceStoragePointer pointer = {.resource=r,.read=dispatch->read_position,.stage=NVN_STAGE_CS};
        if (vk_mem_span_native_input(address, size, 0, &pointer.span, &pointer.capture) != RC_REGISTRY_OK)
            return VK_EXEC_GRAPHICS_UNAVAILABLE;
        pointer.count = vk_mem_span_input_intervals(pointer.capture, address, size, &pointer.ranges);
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
        receipt->pointer_sources[receipt->pointer_count++] = pointer;
    }
    return VK_EXEC_GRAPHICS_READY;
}

'''+s[idx:]
 s=once(s,'''    VkExecGraphicsResult result = VK_EXEC_GRAPHICS_READY;
    if (dispatch->info->pool)
        result = vk_exec_pool_prepare_info''','''    VkExecGraphicsResult result = dispatch_device_pointers_prepare(ex, dispatch);
    if (result == VK_EXEC_GRAPHICS_READY && dispatch->info->pool)
        result = vk_exec_pool_prepare_info''')
 s=once(s,'''    d->images=receipt->images;d->image_count=receipt->count;d->write_plan=receipt->write_plan;
    free(receipt);''','''    d->images=receipt->images;d->image_count=receipt->count;d->write_plan=receipt->write_plan;
    d->pointer_sources = receipt->pointer_sources;
    d->pointer_count = receipt->pointer_count;
    free(receipt);''')
 s=once(s,'''    *c=(EffectInputCapture){.ex=ex,.shader=shader,.stage=st,.native_bindings=d->native_bindings,
        .read_position={d->position.scene,d->position.ordinal-1}};''','''    *c=(EffectInputCapture){.ex=ex,.shader=shader,.stage=st,.native_bindings=d->native_bindings,
        .pointer_sources=d->pointer_sources,.pointer_count=d->pointer_count,
        .read_position={d->position.scene,d->position.ordinal-1}};''')
 # Declarations/readback users hold native backing through their own independent fence owners.
 s=once(s,'    free(receipt->images);\n    free(receipt);','    free(receipt->images);\n    device_storage_pointers_free(receipt->pointer_sources, receipt->pointer_count);\n    free(receipt);')
 s=once(s,'    vk_exec_buffer_transfer_release(d->buffer_transfer);','    vk_exec_buffer_transfer_release(d->buffer_transfer);\n    device_storage_pointers_free(d->pointer_sources, d->pointer_count);')
 # The original input promise survives an ordered GPA retry. The dispatch selection can be reconstructed, but the
 # newly-read device pointer is only valid if it is again chosen under the same still-open source position.
 return s
p=Path('runtime/vk_exec_draw.c');a=p.read_text();b=draw(a)
(base/p).write_text(b,encoding='utf-8')
(base/'dispatch.patch').write_bytes(''.join(difflib.unified_diff(a.splitlines(keepends=True),b.splitlines(keepends=True),'a/'+p.as_posix(),'b/'+p.as_posix())).encode())
