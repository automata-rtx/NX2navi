"""Use the existing offscreen toolchain with the volume shader, oracle and test hooks."""
from pathlib import Path
from runpy import run_path


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
PARENT = BUILD / 'resource-core-hybrid-converted-arrays/focused-native/stage.py'


def main():
    base = PARENT.read_text(encoding='utf-8')
    scope = {'__file__': str(PARENT), '__name__': 'volume_fixture'}
    exec(compile(base, str(PARENT), 'exec'), scope)
    original_loads = scope['loads']
    rep = scope['replace_once']

    def loads(data):
        result = original_loads(data)
        if 'files' in result and 'rebuild_units' in result:
            for rec in result['files'].values():
                rec.setdefault('parent', None)
        return result

    hooks = '''    name = "runtime/volume_observer.inc"
    payload[name] = replace_once(get(name),
        "        if (!r->view || !volume_observer_first(frame, r)) continue;",
        "        if (!r->view) continue;\\n"
        "        extern void focused_volume_used(VkImage, VkImageView, const VkTextureVolumeOrigin *, RcRegistryPosition);\\n"
        "        focused_volume_used(r->image, r->view, &r->origin, position);\\n"
        "        if (!volume_observer_first(frame, r)) continue;").encode()
    name = "runtime/vk_texture_content.h"
    payload[name] = replace_once(get(name),
        "        material_stats.restored++; material_stats.restored_bytes += bytes;",
        "        if (e->pub.type == VK_IMAGE_TYPE_3D) {\\n"
        "            extern void focused_volume_restored(const RcPreparedInput *);\\n"
        "            focused_volume_restored(&m->input);\\n"
        "        }\\n"
        "        material_stats.restored++; material_stats.restored_bytes += bytes;").encode()
    name = "runtime/vk_texture.c"
    payload[name] += b"\\nuint64_t focused_flat_volume_evict(const tex_t *texture, VkImage previous) {\\n"
    payload[name] += b"    lock();\\n    TexKey key;\\n    make_key(texture, &key);\\n"
    payload[name] += b"    Tex *source = nvn_hm_get(&by_key, &key);\\n    TextureFlat3D *copy = source ? source->flat3d : NULL;\\n"
    payload[name] += b"    uint64_t bytes = copy && copy->image.image == previous && copy->material ? copy->material->resident.bytes : 0;\\n"
    payload[name] += b"    uint64_t freed = content_reclaim(UINT64_MAX, 1);\\n"
    payload[name] += b"    uint64_t result = bytes <= freed && source && !source->flat3d ? bytes : 0;\\n"
    payload[name] += b"    unlock();\\n    return result;\\n}\\n"
    roots = []'''
    adapted = rep(base, 'assert pins["parent"] == manifest["effective_source_inputs"][name]',
        'assert pins["parent"] == manifest["effective_source_inputs"].get(name)')
    adapted = rep(adapted, '    roots = []', hooks)
    scope['loads'] = loads
    scope['shaders'] = run_path(str(HERE / 'make_shaders.py'))['shaders']
    scope['probe_program'] = lambda: (HERE / 'probe.inc').read_text(encoding='utf-8')
    body = adapted[adapted.index('def main():'):adapted.index('if __name__ == "__main__":')]
    exec(compile(body, str(PARENT), 'exec'), scope)
    scope['main']()


if __name__ == '__main__':
    main()
