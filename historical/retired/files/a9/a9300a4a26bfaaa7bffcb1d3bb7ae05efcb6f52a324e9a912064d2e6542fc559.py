"""Compose the opt-in Vk122 diagnostic after the sampler lane composes its sources."""
import argparse
from pathlib import Path
import shutil

HERE = Path(__file__).resolve().parent
BASE = HERE.parent / "baseline" / "runtime"
OPERATIONS = {
    "vk_exec_draw.c": (
        ('#include "vk_native_custody.h"', '#include "vk_native_custody.h"\n#include "vk_gpu_output_observer.h"'),
        ('#include "vk_native_custody_draw.inc"',
         '#include "vk_native_custody_draw.inc"\n#include "vk_gpu_output_observer_draw.inc"'),
        ('    cx->n_custody = 0;\n    if (native_opcode == OP_DISPATCH)',
         '    cx->n_custody = 0;\n    if (vk_gpu_output_observer_on()) gpu_output_draw.exec = NULL;\n'
         '    if (native_opcode == OP_DISPATCH)'),
        ('    if (native_opcode) native_dispatch_capture(ex, info, d, native_opcode);',
         '    if (native_opcode) native_dispatch_capture(ex, info, d, native_opcode);\n'
         '    if (vk_gpu_output_observer_on()) gpu_output_capture(ex, info, d, native_opcode);'),
        ('    if (RT_V111) shield_capture(ex,d);',
         '    if (vk_gpu_output_observer_on()) gpu_output_issued(ex, OP_DRAW_IDX, ex->dc->B.st.fs);\n'
         '    if (RT_V111) shield_capture(ex,d);'),
        ('    native_dispatch_issued(ex, OP_DISPATCH);\n    storage_images_written(ex);',
         '    native_dispatch_issued(ex, OP_DISPATCH);\n    storage_images_written(ex);\n'
         '    if (vk_gpu_output_observer_on()) gpu_output_issued(ex, OP_DISPATCH, cs);'),
    ),
    "vk_texture.c": (
        ('#include "vk_native_custody.h"', '#include "vk_native_custody.h"\n#include "vk_gpu_output_observer.h"'),
        ('static void image_owner_replaced(Tex *e, VkImage next) {',
         'static void gpu_output_replaced(const Tex *, VkImage old, VkImage next);\n'
         'static void image_owner_replaced(Tex *e, VkImage next) {\n'
         '    if (e->pub.image != next) gpu_output_replaced(e, e->pub.image, next);'),
        ('static void destroy_tex(Tex *e) {',
         'static void destroy_tex(Tex *e) {\n    gpu_output_replaced(e, e->pub.image, VK_NULL_HANDLE);'),
        ('    if (custody) vk_native_image_begin(e->pub.image);',
         '    if (custody) vk_native_image_begin(e->pub.image);\n'
         '    if (e->pub.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32)\n'
         '        vk_gpu_output_note(e->pub.image, GPU_OUTPUT_DISCARD, vk_upload_recording_sequence(cb));'),
        ('        if (custody) vk_native_image_init(e->pub.image, VK_NATIVE_INIT_ZERO_CLEAR, vk_exec_resource_position(),',
         '        if (e->pub.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32)\n'
         '            vk_gpu_output_note(e->pub.image, GPU_OUTPUT_INIT_CLEAR, vk_upload_recording_sequence(cb));\n'
         '        if (custody) vk_native_image_init(e->pub.image, VK_NATIVE_INIT_ZERO_CLEAR, vk_exec_resource_position(),'),
        ('#include "vk_texture_uses.h"', '#include "vk_texture_uses.h"\n#include "vk_gpu_output_observer_texture.inc"'),
    ),
    "vk_texture_uses.h": (
        ('static void texture_use_active_remove(TextureUseBatch *batch) {',
         '#include "vk_gpu_output_observer_batch.inc"\n\n'
         'static void texture_use_active_remove(TextureUseBatch *batch) {'),
        ('        __atomic_store_n(&batch->handover, TEXTURE_BATCH_SEALED, __ATOMIC_RELEASE);',
         '        __atomic_store_n(&batch->handover, TEXTURE_BATCH_SEALED, __ATOMIC_RELEASE);\n'
         '        if (vk_gpu_output_observer_on()) gpu_output_batch_transition(batch->id, GPU_OUTPUT_BATCH_SEALED);'),
        ('__ATOMIC_RELEASE, __ATOMIC_RELAXED)) abort();\n}\nvoid vk_texture_uses_abandon',
         '__ATOMIC_RELEASE, __ATOMIC_RELAXED)) abort();\n'
         '    if (vk_gpu_output_observer_on()) gpu_output_batch_transition(batch->id, GPU_OUTPUT_BATCH_HANDED);\n'
         '}\nvoid vk_texture_uses_abandon'),
        ('__ATOMIC_RELEASE, __ATOMIC_RELAXED)) abort();\n}\nvoid vk_texture_uses_cancel',
         '__ATOMIC_RELEASE, __ATOMIC_RELAXED)) abort();\n'
         '    if (vk_gpu_output_observer_on()) gpu_output_batch_transition(batch->id, GPU_OUTPUT_BATCH_ABANDONED);\n'
         '}\nvoid vk_texture_uses_cancel'),
        ('    if (batch) {\n        texture_use_active_remove(batch);\n        texture_use_nodes_cancel(batch->head);',
         '    if (batch) {\n        texture_use_active_remove(batch);\n'
         '        if (vk_gpu_output_observer_on()) gpu_output_batch_transition(batch->id, GPU_OUTPUT_BATCH_ABANDONED);\n'
         '        texture_use_nodes_cancel(batch->head);'),
        ('            *link = batch->active_next;\n            texture_use_nodes_cancel(batch->head);',
         '            *link = batch->active_next;\n'
         '            if (vk_gpu_output_observer_on()) gpu_output_batch_transition(batch->id, GPU_OUTPUT_BATCH_ABANDONED);\n'
         '            texture_use_nodes_cancel(batch->head);'),
    ),
    "vk_exec_xfer.c": (
        ('#include "vk_native_custody.h"', '#include "vk_native_custody.h"\n#include "vk_gpu_output_observer.h"'),
        ('static void native_copy_destination(VkExec *ex, const Sub *s, VkNativeImageInit kind) {',
         'static void gpu_output_copy_destination(const Sub *s, unsigned full) {\n'
         '    if (s->img->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32) return;\n'
         '    const int whole = s->aspect == VK_IMAGE_ASPECT_COLOR_BIT && !s->level && !s->layer0 &&\n'
         '        !s->x && !s->y && !s->z && s->nz == 1 && s->w == s->img->width && s->h == s->img->height;\n'
         '    vk_gpu_output_note(s->img->image, whole ? full : GPU_OUTPUT_PARTIAL_COPY, 0);\n'
         '}\n\nstatic void native_copy_destination(VkExec *ex, const Sub *s, VkNativeImageInit kind) {'),
        ('        vk_texture_gpu_written(p->tex);\n    }\n    else',
         '        vk_texture_gpu_written(p->tex);\n'
         '        gpu_output_copy_destination(&s, GPU_OUTPUT_COPY_BUFFER);\n    }\n    else'),
        ('    vk_texture_gpu_written(p->dst);\n    static int lg = -1;',
         '    vk_texture_gpu_written(p->dst);\n'
         '    gpu_output_copy_destination(&d, GPU_OUTPUT_COPY_IMAGE);\n    static int lg = -1;'),
        ('    vk_texture_gpu_written(t);\n    if (img->format == VK_FORMAT_R8G8B8A8_UNORM',
         '    vk_texture_gpu_written(t);\n'
         '    if (img->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && img->type == VK_IMAGE_TYPE_2D &&\n'
         '        img->aspect == VK_IMAGE_ASPECT_COLOR_BIT && img->levels == 1 && img->layers == 1 &&\n'
         '        img->samples == 1 && !rng.baseMipLevel && !rng.baseArrayLayer && rng.layerCount == 1)\n'
         '        vk_gpu_output_note(img->image, GPU_OUTPUT_CLEAR, 0);\n'
         '    if (img->format == VK_FORMAT_R8G8B8A8_UNORM'),
    ),
}


def compose(runtime):
    updates = {}
    for name, operations in OPERATIONS.items():
        target = runtime / name
        original = target if target.exists() else BASE / name
        text = original.read_text(encoding="utf-8")
        for anchor, replacement in operations:
            if text.count(anchor) != 1:
                raise ValueError(f"{name}: ambiguous or missing diagnostic anchor {anchor!r}")
            text = text.replace(anchor, replacement)
        updates[target] = text

    for target, text in updates.items():
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8", newline="\n")
    for path in sorted(HERE.glob("vk_gpu_output_observer*")):
        shutil.copyfile(path, runtime / path.name)
    return [f"runtime/{path.name}" for path in updates] + [
        f"runtime/{path.name}" for path in sorted(HERE.glob("vk_gpu_output_observer*"))
    ]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runtime", type=Path)
    args = parser.parse_args()
    for changed in compose(args.runtime):
        print(changed)
