"""Revalidate attachment content at the actual pass cut after optional renderer writes."""
from pathlib import Path
from argparse import ArgumentParser
from hashlib import sha256
import json


def unique(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one original insertion point: {old}")
    return source.replace(old, new)


def vk_exec(source):
    validate = r"""static void revalidate_native_attachment_versions(VkExec *ex, AttachmentLoad loads[9]) {
    const RcRegistryPosition at = vk_exec_resource_position();
    for (unsigned i = 0; i <= 8; ++i) {
        AttachmentLoad *load = &loads[i];
        if (!load->physical.version) continue;
        const VkExecTarget *target = i == 8 ? &ex->depth : &ex->color[i];
        VkImagePlane predecessor;
        RcRegistryNativeAttachment current = {0};
        uint64_t read_part = 0;
        const VkTexImage *plane = vk_texture_attachment_load(target->tex, target->img, at, ex->fence,
            &predecessor, &current, &read_part);
        if (plane == load->plane && current.version == load->physical.version && read_part == load->read_part)
            continue;
        // The compatibility selection already chose the actual target. A hook can change its contents before this
        // pass even though the underlying image and view stay the same. Do not claim the old content version.
        load->plane = NULL;
        load->physical = (RcRegistryNativeAttachment){0};
        load->diagnosis.reason = "native-version-changed-before-pass";
    }
}

"""
    anchor = "static VkImageView attachment_view_of(VkExec *ex, const VkExecTarget *target, AttachmentLoad load) {"
    source = unique(source, anchor, validate + anchor)
    boundary = "    // Learned targets (VkTexImage.fb_learned) are attached in the feedback layout"
    return unique(source, boundary, "    revalidate_native_attachment_versions(ex, loads);\n" + boundary)


def vk_contact(source):
    anchor = '#include "vk_exec.h"'
    source = unique(source, anchor, anchor + '\n#include "vk_native_custody.h"\n#include "vk_native_image_plane.h"')
    emit = "    vkCmdDispatch(cb, (C.w + 7) / 8, (C.h + 7) / 8, 1);"
    return unique(source, emit, emit + "\n    vk_native_plane_attachment_discard(C.scene->image);")


def compose(source, output):
    output.mkdir(parents=True, exist_ok=True)
    result = {'input_sha256': {}, 'output_sha256': {}}
    for filename, transform in [('vk_exec.c', vk_exec), ('vk_contact.c', vk_contact)]:
        original = (source / filename).read_bytes()
        updated = transform(original.decode('utf-8').replace('\r\n', '\n')).encode('utf-8')
        (output / filename).write_bytes(updated)
        result['input_sha256'][filename] = sha256(original).hexdigest()
        result['output_sha256'][filename] = sha256(updated).hexdigest()
    (output.parent / 'source-verification.json').write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    compose(args.source, args.output)
