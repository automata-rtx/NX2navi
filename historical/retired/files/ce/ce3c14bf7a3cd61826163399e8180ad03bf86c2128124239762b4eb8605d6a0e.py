"""Compose the selected-native direct graphics owner on an exact runtime baseline."""
import argparse
from hashlib import sha256
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent


def replace(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)


def lifetime(text):
    text = replace(text, '#include "vk_regular_buffer.h"',
        '#include "vk_regular_buffer.h"\n#include "direct_sample_native.h"')
    text = replace(text, '    TexturePublicationNative *pending_native;',
        '''    TexturePublicationNative *pending_native;
    TexturePublicationNative *direct_native;
    nvn_hmap direct_native_by_image;''')
    text = replace(text, 'static void texture_publication_use_locked(TextureImagePublication *publication) {',
        '#include "selected_native_sample.inc"\n\nstatic void texture_publication_use_locked(TextureImagePublication *publication) {')
    text = replace(text, 'publication->head != NULL || publication->entry_limit);',
        'publication->head || publication->entry_limit || publication->direct_native);')
    text = replace(text, '''            texture_batch_insert(batch, p->use.instance, &p->use);
        publication->last_batch = batch->id;''', '''            texture_batch_insert(batch, p->use.instance, &p->use);
        direct_native_packet_use(publication, batch);
        publication->last_batch = batch->id;''')
    return replace(text, '    free(publication->entries);\n    free(publication);',
        '    free(publication->entries);\n    direct_native_packet_release(publication);\n    free(publication);')


def draw(text):
    text = replace(text, '#include "vk_cpu_sample.h"', '#include "vk_cpu_sample.h"\n#include "direct_sample_native.h"')
    text = replace(text, '    VkImage bind_images[MAX_DESC];', '''    VkImage bind_images[MAX_DESC];
    VkDirectNativeSample direct_native_issue, direct_native_candidate[8];
    unsigned direct_native_count;''')
    text = replace(text, 'static int cpu_sample_retry_active(const VkExec *ex) {',
        '#include "direct_native_draw.inc"\n\nstatic int cpu_sample_retry_active(const VkExec *ex) {')
    text = replace(text, '''        if (img) view = get_view_actual(ex, img, &v, hv, r->type, storage, image, demanded || flat3d_pool_consuming);''',
        '''        if (img) view = get_view_actual(ex, img, &v, hv, r->type, storage, image, demanded || flat3d_pool_consuming);
        if (demanded && !storage) direct_native_selected_locked(ex, h, *image, view);''')
    text = replace(text, '''        if (img_out) *img_out = m->image;
        if (td_on == 2 && !incomplete) {''', '''        if (img_out) *img_out = m->image;
        if (!incomplete) direct_native_selected_locked(ex, h, m->image, out->imageView);
        if (td_on == 2 && !incomplete) {''')
    text = replace(text, '''        !binding_image_current(cx->pb_key_cur[0], cx->pb_e->images[j]))''',
        '''        !direct_native_memo_current(ex, cx->pb_key_cur[0], cx->pb_e->images[j], cx->pb_e->d[j].image.imageView))''')
    text = replace(text, '                        binding_image_current(h, m->image)) {',
        '                        direct_native_memo_current(ex, h, m->image, m->out.imageView)) {')
    text = replace(text, '    cx->regular_graphics = info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;',
        '''    cx->regular_graphics = info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;
    cx->direct_native_count = 0;
    cx->direct_native_issue.owner = 0;''')
    text = replace(text, '    binding_images_publish(ex, nd);',
        '    binding_images_publish(ex, nd);\n    direct_native_bound(ex, d, nd);')
    return replace(text, '    plane_sample_issued(ex);', '    plane_sample_issued(ex);\n    direct_native_issued(ex);')


def prepared(text):
    return replace(text, '''        if (hit && h) hit = vk_texture_binding_current_locked(NVN_HANDLE_TEX(h), m->image);''',
        '''        if (hit && h) {
            hit = vk_texture_binding_current_locked(NVN_HANDLE_TEX(h), m->image);
            if (hit) direct_native_selected_locked(ex, h, m->image, m->out.imageView);
        }''')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('parent_runtime', type=Path)
    parser.add_argument('--output', type=Path, default=HERE / 'lane')
    args = parser.parse_args()
    runtime = args.output / 'runtime'
    runtime.mkdir(parents=True, exist_ok=True)
    edits = {'vk_exec_draw.c': draw, 'vk_bind_prepared.h': prepared, 'vk_texture_uses.h': lifetime}
    hashes = {}
    for name, edit in edits.items():
        before = (args.parent_runtime / name).read_bytes()
        after = edit(before.decode('utf-8')).encode('utf-8')
        (runtime / name).write_bytes(after)
        hashes[f'runtime/{name}'] = {'parent': sha256(before).hexdigest(), 'candidate': sha256(after).hexdigest()}
    for name in ('direct_sample_native.h', 'direct_native_draw.inc', 'selected_native_sample.inc'):
        after = (HERE / name).read_bytes()
        (runtime / name).write_bytes(after)
        hashes[f'runtime/{name}'] = {'candidate': sha256(after).hexdigest()}
    (args.output / 'composition-manifest.json').write_text(json.dumps({'files': hashes,
        'rebuild_units': ['vk_exec_draw.c', 'vk_texture.c']}, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
