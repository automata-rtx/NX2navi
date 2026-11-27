"""Stage bounded original D32 alias evidence on an existing direct source composition."""
import argparse
from hashlib import sha256
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent


def replace(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f'Expected one source anchor for {before!r}')
    return source.replace(before, after)


def draw(text):
    text = replace(text, '#include "vk_native_custody.h"',
        '#include "vk_native_custody.h"\n#include "tex.h"\n#include "depth_alias_observer.h"')
    text = replace(text, '    unsigned direct_native_count;',
        '    unsigned direct_native_count;\n    DepthAuditDraw depth_audit;\n    int depth_audit_active;')
    text = replace(text, '// Marks the attachments the draw with state s writes,',
        '#include "depth_alias_observer.inc"\n\n// Marks the attachments the draw with state s writes,')
    text = replace(text, '''                    current = 0;
                    break;
                }
            }
        }
        descriptor += count;''', '''                    current = 0;
                    break;
                }
                if (ex->dc->depth_audit_active)
                    depth_audit_note_locked(ex, b, k, handle, image, &ex->dc->bind_d[descriptor + k].image);
            }
        }
        descriptor += count;''')
    text = replace(text, '    vk_exec_targets_written(ex, plane_targets_issued(ex), feedback_writes(ex, &ex->dc->B.st));',
        '''    uint32_t target_writes = feedback_writes(ex, &ex->dc->B.st);
    vk_exec_targets_written(ex, plane_targets_issued(ex), target_writes);
    if (original_graphics) depth_audit_draw_issued(ex, target_writes);''')
    text = replace(text, 'static void binding_images_prepared(DrawCtx *cx, const PreparedBindings *prepared) {',
        'static void binding_images_prepared(VkExec *ex, const PreparedBindings *prepared) {\n    DrawCtx *cx = ex->dc;')
    text = replace(text, '''        for (uint32_t k = 0; k < op->count; k++)
            cx->bind_images[op->first + k] = prepared->slot[op->first + k].texture.image;''',
        '''        for (uint32_t k = 0; k < op->count; k++) {
            const uint32_t j = op->first + k;
            cx->bind_images[j] = prepared->slot[j].texture.image;
            if (cx->depth_audit_active && op->kind == VK_BR_TEXTURE)
                depth_audit_note(ex, op->binding, k, prepared_handle(ex, &recipe->input[j]),
                    cx->bind_images[j], &prepared->desc[j].image);
        }''')
    text = replace(text, '    if (prepared) binding_images_prepared(cx, prepared);',
        '    if (prepared) binding_images_prepared(ex, prepared);')
    text = replace(text, '    cx->direct_native_issue.owner = 0;',
        '''    cx->direct_native_issue.owner = 0;
    cx->depth_audit_active = cx->regular_graphics && depth_audit_possible(ex);
    cx->depth_audit.cut = (RcRegistryPosition){0};''')
    text = replace(text, 'choose_binding_route:\n    observe_route',
        'choose_binding_route:\n    cx->depth_audit.cut = (RcRegistryPosition){0};\n    observe_route')
    text = replace(text, '    cx->pb_e = NULL;\n    if (!recipe && gfx',
        '''    // The fast check above observed a tentative old packet. A new resolution owns the final descriptors.
    cx->depth_audit.cut = (RcRegistryPosition){0};
    cx->pb_e = NULL;
    if (!recipe && gfx''')
    text = replace(text, '''                        if (plane_sample_bind(ex, b, h, nd + k, &o[k].image)) {
                            o[k].w[2]''', '''                        if (plane_sample_bind(ex, b, h, nd + k, &o[k].image)) {
                            depth_audit_note_locked(ex, b, k, h, cx->bind_images[nd + k], &o[k].image);
                            o[k].w[2]''')
    text = replace(text, '''                    if (pb_take(ex, b, nd + k, k, &o[k])) {
                        if (observe_read)''', '''                    if (pb_take(ex, b, nd + k, k, &o[k])) {
                        if (locked) depth_audit_note_locked(ex, b, k, h, cx->bind_images[nd + k], &o[k].image);
                        else depth_audit_note(ex, b, k, h, cx->bind_images[nd + k], &o[k].image);
                        if (observe_read)''')
    return replace(text, '                    vk_exec_frame.bind_tex_ns += (uint64_t)(bt_now() - tt);\n',
        '''                    if (locked) depth_audit_note_locked(ex, b, k, h, cx->bind_images[nd + k], &o[k].image);
                    else depth_audit_note(ex, b, k, h, cx->bind_images[nd + k], &o[k].image);
                    vk_exec_frame.bind_tex_ns += (uint64_t)(bt_now() - tt);
''')


def texture(text):
    return replace(text, '#include "native_sample_origin.inc"', '''#include "depth_alias_observer.h"

int vk_texture_depth_audit_slot_locked(int id, VkImage image, tex_t *authored, uint64_t *registration,
                                      VkExtent2D *native_extent) {
    if (id < 0 || id >= ntslots || !tslots[id].used ||
        !tslots[id].t.mem || !tslots[id].t.L.size) return 0;
    const TexSlot *slot = &tslots[id];
    const Tex *cached = slot->ce;
    if (cached && slot->cgen == agen[sinfo[id] & 0xffff] && cached->pub.image == image && !cached->pub.gone) {
        if (cached->pub.format != VK_FORMAT_D32_SFLOAT) return 0;
        *native_extent = (VkExtent2D){cached->pub.width, cached->pub.height};
    }
    *authored = slot->t;
    *registration = sinfo[id] >> 16;
    return 1;
}

uint64_t vk_texture_depth_audit_part_locked(uint64_t fence) {
    const TextureUseBatch *batch = texture_use_active(fence, 0);
    return batch ? batch->id : 0;
}

#include "native_sample_origin.inc"''')


def exec_main(text):
    text = replace(text, '#include "vk_exec.h"', '#include "vk_exec.h"\n#include "depth_alias_observer.h"')
    text = replace(text, 'static void copy_observe_depth_writer(', '''static void depth_audit_target(const VkExec *ex, const VkExecTarget *target, const char *kind,
                               VkImageView view, VkImageLayout layout, VkRect2D box, int qualified, int whole) {
    if (target->format != VK_FORMAT_D32_SFLOAT) return;
    VkImageSubresourceRange sub = {target->aspect, target->level, 1, target->base_layer, target->layers};
    vk_depth_audit_later(ex, kind, target->tex, target->image, view, target->format, layout, sub, box,
        (VkExtent2D){target->width, target->height}, qualified, whole);
}

static void copy_observe_depth_writer(''')
    text = replace(text, '''    vkCmdBeginRendering(ex->cb, &ri);
    if (ri.pDepthAttachment && ri.pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)''',
        '''    vkCmdBeginRendering(ex->cb, &ri);
    vk_depth_audit_pass(ex, ri.pDepthAttachment, ri.renderArea);
    if (ri.pDepthAttachment && ri.pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)''')
    text = replace(text, '        resource_target_capture(ex, 8, &ex->depth);',
        '''        resource_target_capture(ex, 8, &ex->depth);
        if (da.imageView && da.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD)
            depth_audit_target(ex, &ex->depth, "load", da.imageView, da.imageLayout, ri.renderArea,
                !!loads[8].plane, ri.renderArea.extent.width == d->width && ri.renderArea.extent.height == d->height);
        if (da.imageView && da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
            depth_audit_target(ex, &ex->depth, "clear", da.imageView, da.imageLayout, ri.renderArea, -1,
                ri.renderArea.extent.width == d->width && ri.renderArea.extent.height == d->height);''')
    text = replace(text, '''    if ((a->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) && a->colorAttachment < 8 && vk_present_observe_on()) {''',
        '''    if ((a->aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) && target->format == VK_FORMAT_D32_SFLOAT)
        depth_audit_target(ex, target, "clear", VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, cr.rect, -1,
            !cr.rect.offset.x && !cr.rect.offset.y && cr.rect.extent.width == target->width &&
            cr.rect.extent.height == target->height && cr.layerCount == target->layers);
    if ((a->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) && a->colorAttachment < 8 && vk_present_observe_on()) {''')
    return replace(text, '''        } else vk_texture_attachment_storage_written(t->image, t->img->addr);
        return;
    }
    VkClearAttachment a = {.aspectMask = asp};''', '''        } else vk_texture_attachment_storage_written(t->image, t->img->addr);
        if (asp & VK_IMAGE_ASPECT_DEPTH_BIT)
            depth_audit_target(ex, t, "clear", VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL,
                (VkRect2D){{0, 0}, {t->width, t->height}}, -1, 1);
        return;
    }
    VkClearAttachment a = {.aspectMask = asp};''')


def transfer(text):
    text = replace(text, '#include "vk_native_custody.h"', '#include "vk_native_custody.h"\n#include "depth_alias_observer.h"')
    text = replace(text, 'static void copy_buffer_image(', '''static void depth_audit_transfer(const VkExec *ex, const char *kind, const tex_t *texture, const Sub *source,
                                 VkImage image, VkImageSubresourceLayers layers, VkOffset3D origin,
                                 VkExtent3D extent, int qualified) {
    if (source->img->format != VK_FORMAT_D32_SFLOAT || layers.aspectMask != VK_IMAGE_ASPECT_DEPTH_BIT) return;
    VkImageSubresourceRange sub = {layers.aspectMask, layers.mipLevel, 1, layers.baseArrayLayer, layers.layerCount};
    VkRect2D box = {{origin.x, origin.y}, {extent.width, extent.height}};
    VkExtent2D full = {max1(source->img->width >> layers.mipLevel), max1(source->img->height >> layers.mipLevel)};
    int whole = !origin.x && !origin.y && extent.width == full.width && extent.height == full.height;
    vk_depth_audit_later(ex, kind, texture, image, VK_NULL_HANDLE, source->img->format,
        VK_IMAGE_LAYOUT_GENERAL, sub, box, full, qualified, whole);
}

static void copy_buffer_image(''')
    text = replace(text, '        vkCmdCopyImageToBuffer(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, m.buffer, 1, &c);',
        '''        vkCmdCopyImageToBuffer(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, m.buffer, 1, &c);
        depth_audit_transfer(ex, "t2b", p->tex, &s, input, c.imageSubresource, c.imageOffset, c.imageExtent,
            image_read.part != 0);''')
    return replace(text, '        vkCmdCopyImage(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, d.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);',
        '''        vkCmdCopyImage(ex->cb, input, VK_IMAGE_LAYOUT_GENERAL, d.img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        depth_audit_transfer(ex, "t2t", p->src, &s, input, cp.srcSubresource, cp.srcOffset, cp.extent, output.native != NULL);''')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path, help='parent runtime with the original direct-source selector applied')
    parser.add_argument('output', type=Path, help='ignored source composition')
    parser.add_argument('--fallback', type=Path, help='base runtime supplying units omitted from a partial composition')
    args = parser.parse_args()
    runtime = args.output / 'runtime'
    runtime.mkdir(parents=True, exist_ok=True)
    edits = {'vk_exec_draw.c': draw, 'vk_exec.c': exec_main, 'vk_exec_xfer.c': transfer, 'vk_texture.c': texture}
    pins = {}
    for name, change in edits.items():
        original = args.runtime / name
        if not original.is_file() and args.fallback:
            original = args.fallback / name
        before = original.read_bytes()
        after = change(before.decode('utf-8')).encode('utf-8')
        (runtime / name).write_bytes(after)
        pins[f'runtime/{name}'] = {'parent': sha256(before).hexdigest(), 'candidate': sha256(after).hexdigest()}
    for name in ('depth_alias_observer.h', 'depth_alias_observer.inc'):
        after = (HERE / name).read_bytes()
        (runtime / name).write_bytes(after)
        pins[f'runtime/{name}'] = {'candidate': sha256(after).hexdigest()}
    (args.output / 'composition-manifest.json').write_text(json.dumps({'files': pins,
        'rebuild_units': list(edits)}, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
