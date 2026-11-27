from pathlib import Path

root=Path(__file__).resolve().parent
lane=root/'lane/runtime'
base=root/'baseline/runtime'
def edit(name,old,new):
    path=lane/name
    src=path if path.exists() else base/name
    text=src.read_text(encoding='utf-8-sig')
    assert text.count(old)==1, (name,old,text.count(old))
    path.write_text(text.replace(old,new),encoding='utf-8',newline='\n')

edit('vk_native_custody.h','void vk_native_image_output_complete(const VkNativeOutputVersion *);',
     '''void vk_native_image_output_complete(const VkNativeOutputVersion *);
void vk_native_image_output_place(VkImage, const VkNativePlacement *);
enum {
    VK_NATIVE_OUTPUT_STORAGE, VK_NATIVE_OUTPUT_ATTACHMENT, VK_NATIVE_OUTPUT_TARGET_BOOKKEEPING,
    VK_NATIVE_OUTPUT_TRANSFER, VK_NATIVE_OUTPUT_UPLOAD, VK_NATIVE_OUTPUT_EFFECTS
};
typedef struct {
    RcRegistryPosition cuts[VK_NATIVE_OUTPUT_EFFECTS];
    uint64_t counts[VK_NATIVE_OUTPUT_EFFECTS], duplicate[VK_NATIVE_OUTPUT_EFFECTS];
    RcRegistryPosition completed;
    uint64_t completed_batch;
    int completed_full;
} VkNativeOutputTrace;
void vk_native_image_output_effect(VkImage, RcRegistryPosition, unsigned kind);
int vk_native_image_output_trace(VkImage, VkNativeOutputTrace *);''')
edit('vk_native_custody_memory.inc','    VkNativeOutputVersion completed_output;\n    unsigned uses;',
     '    VkNativeOutputVersion completed_output;\n    VkNativeOutputTrace output_trace;\n    unsigned uses;\n'
     '    int output_plane;')
edit('vk_native_custody_memory.inc','void vk_native_image_place(VkImage image, const VkNativePlacement *placement) {',
     'static void native_image_place(VkImage image, const VkNativePlacement *placement, int output_plane) {')
edit('vk_native_custody_memory.inc',
     '    hold->fact = (VkNativeImageFact){.generation = generation, .placement = *placement};\n'
     '    hold->completed_output = (VkNativeOutputVersion){0};\n    plat_rmutex_unlock(&cmd_lock);\n}',
     '''    hold->fact = (VkNativeImageFact){.generation = generation, .placement = *placement};
    hold->completed_output = (VkNativeOutputVersion){0};
    hold->output_trace = (VkNativeOutputTrace){0};
    hold->output_plane = output_plane;
    plat_rmutex_unlock(&cmd_lock);
}

void vk_native_image_place(VkImage image, const VkNativePlacement *placement) {
    native_image_place(image, placement, 0);
}

void vk_native_image_output_place(VkImage image, const VkNativePlacement *placement) {
    native_image_place(image, placement, 1);
}''')
edit('vk_native_custody_memory.inc','    hold->completed_output = (VkNativeOutputVersion){0};\n    plat_rmutex_unlock(&cmd_lock);\n}',
     '    hold->completed_output = (VkNativeOutputVersion){0};\n'
     '    hold->output_trace = (VkNativeOutputTrace){0};\n    plat_rmutex_unlock(&cmd_lock);\n}')
edit('vk_memory.c','#include "vk_native_custody_memory.inc"',
     '''#include "vk_native_custody_memory.inc"

void vk_native_image_output_effect(VkImage image, RcRegistryPosition at, unsigned kind) {
    if (!image || !rc_registry_position_valid(at) || kind >= VK_NATIVE_OUTPUT_EFFECTS) return;
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    if (hold && hold->output_plane) {
        VkNativeOutputTrace *trace = &hold->output_trace;
        int order = rc_registry_position_compare(at, trace->cuts[kind]);
        if (order > 0) {
            trace->cuts[kind] = at;
            trace->counts[kind]++;
        } else if (!order) trace->duplicate[kind]++;
        // A late parallel receipt cannot replace a later original cut.
    }
    plat_rmutex_unlock(&cmd_lock);
}

int vk_native_image_output_trace(VkImage image, VkNativeOutputTrace *out) {
    if (!image) return 0;
    native_image_lock();
    const VkNativeImageHold *hold = *native_image_link(image);
    const int known = hold && hold->output_plane;
    if (known) {
        *out = hold->output_trace;
        out->completed = hold->completed_output.position;
        out->completed_batch = hold->completed_output.batch;
        out->completed_full = hold->completed_output.coverage.full;
    }
    plat_rmutex_unlock(&cmd_lock);
    return known;
}''')
edit('vk_texture.c',
     '    else if (output_placement.original.interval.mapping) vk_native_image_place(img, &output_placement);',
     '    else if (output_placement.original.interval.mapping) vk_native_image_output_place(img, &output_placement);')
edit('vk_texture.c',
     '    if (!agpu || done > 0) {\n        if (!++e->content_revision) rt_fatal("vk: texture content revision exhausted");',
     '    if (!agpu || done > 0) {\n'
     '        if (native_output_shape(e))\n'
     '            vk_native_image_output_effect(e->pub.image, vk_exec_resource_position(), VK_NATIVE_OUTPUT_UPLOAD);\n'
     '        if (!++e->content_revision) rt_fatal("vk: texture content revision exhausted");')
edit('vk_exec_draw.c',
     '        if (nvn_gpu_only(cx->storage_writes[i].addr))\n            vk_native_image_effect(cx->storage_writes[i].image, vk_exec_resource_position());',
     '        if (nvn_gpu_only(cx->storage_writes[i].addr)) {\n'
     '            const RcRegistryPosition at = vk_exec_resource_position();\n'
     '            vk_native_image_effect(cx->storage_writes[i].image, at);\n'
     '            vk_native_image_output_effect(cx->storage_writes[i].image, at, VK_NATIVE_OUTPUT_STORAGE);\n'
     '        }')
edit('vk_exec.c',
     '    vk_texture_storage_written(image, addr);\n}',
     '    vk_texture_storage_written(image, addr);\n'
     '    if (nvn_gpu_only(addr))\n'
     '        vk_native_image_output_effect(image, vk_exec_resource_position(), VK_NATIVE_OUTPUT_TARGET_BOOKKEEPING);\n}')
edit('vk_exec.c',
     '        resource_effects_image_owned(t->binding.image, t->range.offset, t->binding.hold);',
     '        resource_effects_image_owned(t->binding.image, t->range.offset, t->binding.hold);\n'
     '        if (nvn_gpu_only(t->range.offset))\n'
     '            vk_native_image_output_effect((VkImage)(uintptr_t)t->binding.image, vk_exec_resource_position(),\n'
     '                                          VK_NATIVE_OUTPUT_ATTACHMENT);')
edit('vk_exec_xfer.c',
     '    vk_gpu_output_note(s->img->image, whole ? full : GPU_OUTPUT_PARTIAL_COPY, 0);',
     '    vk_gpu_output_note(s->img->image, whole ? full : GPU_OUTPUT_PARTIAL_COPY, 0);\n'
     '    vk_native_image_output_effect(s->img->image, vk_exec_resource_position(), VK_NATIVE_OUTPUT_TRANSFER);')
edit('vk_exec_xfer.c','        vk_gpu_output_note(img->image, GPU_OUTPUT_CLEAR, 0);',
     '        {\n            vk_gpu_output_note(img->image, GPU_OUTPUT_CLEAR, 0);\n'
     '            vk_native_image_output_effect(img->image, vk_exec_resource_position(), VK_NATIVE_OUTPUT_TRANSFER);\n'
     '        }')
