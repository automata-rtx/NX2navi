from pathlib import Path

root=Path(__file__).resolve().parent

def compose(name, edits):
    text=(root/'baseline/runtime'/name).read_text()
    for a,b in edits:
        assert text.count(a)==1,(name,a,text.count(a))
        text=text.replace(a,b)
    (root/'lane/runtime'/name).write_text(text,encoding='utf-8',newline='\n')

compose('vk_native_custody.h',[
 ('#include "vk_native_effects.h"', '#include "vk_native_effects.h"\n#include "vk_native_output.h"'),
 ('typedef struct {\n    uint64_t generation;\n    VkNativeImageInit init;',
  '''typedef struct {
    VkNativeImageHold *hold;
    VkImage image;
    RcInterval interval;
    uint64_t batch, owner, registration, requested_serial, selected_serial;
    uint32_t width, height;
} VkNativeOutputTarget;

typedef struct {
    VkNativeOutputTarget target;
    VkNativeOutputCoverage coverage;
    RcRegistryPosition position;
    VkDescriptorBufferInfo packet;
    VkImageView view;
    uint64_t program, fence, batch;
    int32_t words[4];
} VkNativeOutputVersion;

int vk_texture_native_output_target_locked(int id, VkImage image, VkNativeOutputTarget *);
void vk_texture_native_output_issued(VkNativeOutputVersion *);
void vk_native_image_output_complete(const VkNativeOutputVersion *);

typedef struct {
    uint64_t generation;
    VkNativeImageInit init;'''),
 ('    uint32_t content_slot;\n} VkNativeImageFact;',
  '    uint32_t content_slot;\n    VkNativeOutputVersion completed_output;\n} VkNativeImageFact;'),
])
compose('vk_native_custody_memory.inc',[
 ('static VkNativeImageHold *native_image_detach(VkImage image) {',
  '''// Completion owns the historical written region. A newer or unknown effect can still prevent its reuse.
void vk_native_image_output_complete(const VkNativeOutputVersion *version) {
    native_image_lock();
    VkNativeImageHold *hold = version->target.hold;
    if (hold->uses && hold->fact.generation == version->target.owner && hold->image == version->target.image &&
        rc_registry_position_compare(hold->fact.completed_output.position, version->position) < 0) {
        hold->fact.completed_output = *version;
        hold->fact.completed_output.target.hold = NULL;
    }
    plat_rmutex_unlock(&cmd_lock);
}

static VkNativeImageHold *native_image_detach(VkImage image) {'''),
])
compose('vk_texture.c',[
 ('static int native_mapping_layout(const Tex *e) {',
  '''static int native_output_layout(const Tex *e) {
    const VkTexImage *image = &e->pub;
    return !image->mirrored && nvn_gpu_only(image->addr) && image->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 &&
        image->type == VK_IMAGE_TYPE_2D && image->aspect == VK_IMAGE_ASPECT_COLOR_BIT && image->scale <= 1 &&
        !image->skip && image->levels == 1 && image->layers == 1 && image->samples == 1 &&
        e->t.d.target == NVN_TEXTURE_TARGET_2D && (image->usage & VK_IMAGE_USAGE_STORAGE_BIT);
}

static int native_output_shape(const Tex *e) {
    return e->alloc && !e->bound_to && native_output_layout(e);
}

static int native_mapping_layout(const Tex *e) {'''),
 ('    if (native_mapping_layout(e)) vk_native_mapping_capture(t, &original);',
  '''    if (native_mapping_layout(e)) vk_native_mapping_capture(t, &original);
    VkNativeMapping output_original = {0};
    if (native_output_layout(e)) vk_native_mapping_capture(t, &output_original);
    VkNativePlacement output_placement = {0};'''),
 ('            if (native_custody_shape(q) && vk_native_image_busy(q->pub.image)) continue;',
  '            if ((native_custody_shape(q) || native_output_shape(q)) && vk_native_image_busy(q->pub.image)) continue;'),
 ('        if (original.interval.mapping) {\n            VkMemoryRequirements requirements;',
  '''        if (output_original.interval.mapping) {
            VkMemoryRequirements requirements;
            VkNativeMapping current;
            vkGetImageMemoryRequirements(c->device, img, &requirements);
            if (native_placement_independent(&output_original, &own, &requirements) &&
                vk_native_mapping_capture(t, &current) && vk_native_mapping_equal(&output_original, &current))
                output_placement = (VkNativePlacement){.original = output_original, .memory = own.deviceMemory,
                    .offset = own.offset, .size = requirements.size, .alignment = requirements.alignment};
        }
        if (original.interval.mapping) {
            VkMemoryRequirements requirements;'''),
 ('    if (native_custody_shape(e)) vk_native_image_place(img, &e->native_placement);',
  '    if (native_custody_shape(e)) vk_native_image_place(img, &e->native_placement);\n'
  '    else if (output_placement.original.interval.mapping) vk_native_image_place(img, &output_placement);'),
 ('    if (custody) vk_native_image_begin(e->pub.image);',
  '    if (custody || native_output_shape(e)) vk_native_image_begin(e->pub.image);'),
 ('    if (native_custody_shape(e)) vk_native_image_effect(e->pub.image, vk_exec_resource_position());',
  '    if (native_custody_shape(e) || native_output_shape(e))\n'
  '        vk_native_image_effect(e->pub.image, vk_exec_resource_position());'),
])
compose('vk_texture_uses.h',[
 ('struct TextureUseBatch {',
  '''typedef struct TextureOutputUse {
    VkNativeOutputVersion version;
    struct TextureOutputUse *next;
} TextureOutputUse;

struct TextureUseBatch {'''),
 ('    TextureNativeUse *native;\n    TextureSamplerUse *samplers;',
  '    TextureNativeUse *native;\n    TextureSamplerUse *samplers;\n    TextureOutputUse *outputs;'),
 ('    uint32_t nodes, batches, publications, native_nodes;',
  '    uint32_t nodes, batches, publications, native_nodes, output_nodes;'),
 ('static void texture_native_uses_release(TextureUseBatch *batch) {',
  '#include "vk_native_output_texture.inc"\n\n'
  'static void texture_native_uses_release(TextureUseBatch *batch) {\n'
  '    texture_output_uses_release(batch);'),
])
compose('vk_exec_draw.c',[
 ('    VkImage bind_images[MAX_DESC];',
  '    VkImage bind_images[MAX_DESC];\n'
  '    struct NativeOutputDispatch {\n'
  '        VkNativeOutputTarget target;\n'
  '        VkDescriptorBufferInfo packet;\n'
  '        RcRegistryPosition at;\n'
  '        uint64_t fence, program;\n'
  '        VkImageView view;\n'
  '        CbRes *packet_owner;\n'
  '        VkNativeOutputCoverage coverage;\n'
  '        int32_t words[4];\n'
  '    } native_output;'),
 ('#include "vk_native_custody_draw.inc"',
  '#include "vk_native_custody_draw.inc"\n'
  'typedef struct NativeOutputDispatch NativeOutputDispatch;\n'
  '#include "vk_native_output_draw.inc"'),
 ('    cx->n_custody = 0;\n    if (vk_gpu_output_observer_on())',
  '    cx->n_custody = 0;\n    if (native_opcode == OP_DISPATCH) cx->native_output = (NativeOutputDispatch){0};\n'
  '    if (vk_gpu_output_observer_on())'),
 ('    if (native_opcode) native_dispatch_capture(ex, info, d, native_opcode);',
  '    if (native_opcode) native_dispatch_capture(ex, info, d, native_opcode);\n'
  '    if (native_opcode == OP_DISPATCH) native_output_capture(ex, info, d);'),
 ('    native_dispatch_issued(ex, OP_DISPATCH);\n    storage_images_written(ex);',
  '    native_dispatch_issued(ex, OP_DISPATCH);\n'
  '    storage_images_written(ex);\n'
  '    native_output_issued(ex);'),
])
