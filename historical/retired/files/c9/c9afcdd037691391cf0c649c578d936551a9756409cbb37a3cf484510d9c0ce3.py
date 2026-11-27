"""Move eligible physical graphics samples behind the original-slot provider."""
import argparse
from hashlib import sha256
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent


def edit(text, before, after):
    assert text.count(before) == 1, before
    return text.replace(before, after)


def texture(text):
    text = edit(text, '    uint8_t sample_owned;         // ce was published by explicit sampled preparation under cgen',
        '    uint8_t sample_owned;         // provider that published ce under cgen')
    text = edit(text, 'typedef struct {\n    struct Tex *ce;',
        'enum { SLOT_SAMPLE_COMPATIBILITY, SLOT_SAMPLE_CPU, SLOT_SAMPLE_NATIVE };\ntypedef struct {\n    struct Tex *ce;')
    text = edit(text, '    if (!s->sample_owned) return VK_TEXTURE_SAMPLE_PREPARE;',
        '    if (s->sample_owned != SLOT_SAMPLE_CPU) return VK_TEXTURE_SAMPLE_PREPARE;')
    text = edit(text, 'int own_identity = e && s->sample_owned;',
        'int own_identity = e && s->sample_owned == SLOT_SAMPLE_CPU;')
    text = edit(text, '    s->sample_owned = 1;', '    s->sample_owned = SLOT_SAMPLE_CPU;')
    old = text.index('    Tex *e = nvn_hm_get(&by_key, &k);', text.index('static Tex *slot_resolve('))
    end = text.index('    resolve_stale = stale;', old)
    text = text[:old] + '''    int cpu_slot = tex_mirrored(&s->t);
    Tex *own;
    Tex *e = slot_resident_choice(s, &k, cpu_slot, &own);
    int stale = 0;
    if (!e) {
        if (cpu_slot && s->finalized && own && own->released && own->material && !own->pub.image)
            content_require_resident(own);
        if (!cpu_slot) e = own && own->superseded ? NULL : own;
        else if (s->finalized && stale_kept(own)) e = own, n_stale_kept++;
        else if (s->finalized) stale = 1, n_stale++, n_stale_hm += terrain_heightmap(&s->t);
    }
''' + text[end:]
    return edit(text, 'static Tex *slot_resolve(TexSlot *s, view_t *view, int *has_view) {',
        '#include "native_sample_origin.inc"\n\nstatic Tex *slot_resolve(TexSlot *s, view_t *view, int *has_view) {')


def draw(text):
    text = edit(text, 'static SubRange sampled_sub(uint64_t h, uint16_t type) {   // texture lock held',
        'static SubRange sampled_sub(VkExec *ex, uint64_t h, uint16_t type) {   // texture lock held')
    text = edit(text, '    const VkTexImage *img = vk_texture_by_id_locked((int)(h & 0xfffff), &v, &hv);\n'
        '    if (img && res_view_type(type) == VK_IMAGE_VIEW_TYPE_3D && img->type == VK_IMAGE_TYPE_2D) {',
        '''    const VkTexImage *img = NULL;
    VkDirectSourceStatus status = direct_source_for(ex, h, type, &img, &v, &hv);
    if (status == VK_DIRECT_SOURCE_DEFERRED) return (SubRange){0};
    if (status == VK_DIRECT_SOURCE_OTHER) img = vk_texture_by_id_locked(NVN_HANDLE_TEX(h), &v, &hv);
    if (img && res_view_type(type) == VK_IMAGE_VIEW_TYPE_3D && img->type == VK_IMAGE_TYPE_2D) {''')
    assert text.count('sampled_sub(h, res[r].type)') == 2
    text = text.replace('sampled_sub(h, res[r].type)', 'sampled_sub(ex, h, res[r].type)')
    text = edit(text, '    uint32_t fbl = RWT_CALL(RWT_STAGE_TARGET, feedback_prepare(ex, fs));',
        '    uint32_t fbl = RWT_CALL(RWT_STAGE_TARGET, feedback_prepare(ex, fs));\n    if (vk_texture_deferred()) return 0;')
    return edit(text, '''    if (storage || r->exact || vk_dlaa_swap_img || twin_dispatch || ex->dc->mo_ovr_on)
        return vk_texture_by_id_locked(id, view, has_view);
    VkTextureSample sample = {0};
    VkTextureSampleStatus status = vk_texture_sample_query_locked(id, &sample);
    if (status == VK_TEXTURE_SAMPLE_PREPARE)
        status = vk_texture_sample_prepare_locked(id, &sample);
    if (status == VK_TEXTURE_SAMPLE_FALLBACK)
        return vk_texture_by_id_locked(id, view, has_view);
    if (status != VK_TEXTURE_SAMPLE_READY) return NULL;
    vk_texture_sample_use_locked(&sample);
    if (view) *view = sample.view;
    if (has_view) *has_view = sample.has_view;
    return sample.image;''', '''    if (storage || vk_dlaa_swap_img || twin_dispatch || ex->dc->mo_ovr_on)
        return vk_texture_by_id_locked(id, view, has_view);
    if (!r->exact) {
        VkTextureSample sample = {0};
        VkTextureSampleStatus status = vk_texture_sample_query_locked(id, &sample);
        if (status == VK_TEXTURE_SAMPLE_PREPARE) status = vk_texture_sample_prepare_locked(id, &sample);
        if (status == VK_TEXTURE_SAMPLE_READY) {
            vk_texture_sample_use_locked(&sample);
            if (view) *view = sample.view;
            if (has_view) *has_view = sample.has_view;
            return sample.image;
        }
        if (status != VK_TEXTURE_SAMPLE_FALLBACK) return NULL;
    }
    if (ex->dc->regular_graphics) {
        const VkTexImage *native = NULL;
        VkDirectSourceStatus status = direct_source_for(ex, h, r->type, &native, view, has_view);
        if (status != VK_DIRECT_SOURCE_OTHER) return native;
    }
    return vk_texture_by_id_locked(id, view, has_view);''')


def declaration(text):
    text = edit(text, '    uint8_t bound, gpu_owned;',
        '    uint8_t bound, gpu_owned, direct_source;\n    uint64_t authored_serial;')
    return text + '''
typedef enum { VK_DIRECT_SOURCE_OTHER, VK_DIRECT_SOURCE_READY, VK_DIRECT_SOURCE_DEFERRED } VkDirectSourceStatus;
VkDirectSourceStatus vk_texture_direct_source_locked(int, const VkTexImage **, view_t *, int *);
'''


def binding(text):
    text = '''static VkDirectSourceStatus direct_source_for(const VkExec *ex, uint64_t handle, uint16_t type,
                                             const VkTexImage **image, view_t *view, int *has_view) {
    if (!ex->in_pass || !handle || res_view_type(type) != VK_IMAGE_VIEW_TYPE_2D || (type & 0x200) ||
        vk_dlaa_swap_img || ex->dc->mo_ovr_on || ex->tonemap_extent.width) return VK_DIRECT_SOURCE_OTHER;
    return vk_texture_direct_source_locked(NVN_HANDLE_TEX(handle), image, view, has_view);
}

''' + text
    text = edit(text, 'image=%p view=%p usage=%#x layout=%u bound=%u gpu_owned=%u",',
        'image=%p view=%p usage=%#x layout=%u bound=%u gpu_owned=%u source=%u authored_serial=%llu",')
    return edit(text, '(void *)r->image, (void *)r->view, r->usage, r->layout, r->bound, r->gpu_owned);',
        '(void *)r->image, (void *)r->view, r->usage, r->layout, r->bound, r->gpu_owned,\n'
        '           r->direct_source, (unsigned long long)r->authored_serial);')


def evidence(text):
    return edit(text, '        .image = image, .view = view, .usage = entry->pub.usage, .bound = entry->pub.bound, .gpu_owned = entry->pub.gpu_owned};',
        '''        .image = image, .view = view, .usage = entry->pub.usage, .bound = entry->pub.bound, .gpu_owned = entry->pub.gpu_owned,
        .direct_source = slot->sample_owned == SLOT_SAMPLE_NATIVE ? (fact.placement.original.interval.mapping ? 1 : 2) : 0,
        .authored_serial = slot->t.serial};''')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('parent_runtime', type=Path)
    parser.add_argument('--output', type=Path, default=HERE / 'origin')
    args = parser.parse_args()
    runtime = args.output / 'runtime'
    runtime.mkdir(parents=True, exist_ok=True)
    edits = {'vk_texture.c': texture, 'vk_exec_draw.c': draw, 'direct_sample_native.h': declaration,
             'direct_native_draw.inc': binding, 'selected_native_sample.inc': evidence}
    pins = {}
    for name, change in edits.items():
        before = (args.parent_runtime / name).read_bytes()
        after = change(before.decode('utf-8')).encode('utf-8')
        (runtime / name).write_bytes(after)
        pins[f'runtime/{name}'] = {'parent': sha256(before).hexdigest(), 'candidate': sha256(after).hexdigest()}
    include = 'native_sample_origin.inc'
    after = (HERE / include).read_bytes()
    (runtime / include).write_bytes(after)
    pins[f'runtime/{include}'] = {'candidate': sha256(after).hexdigest()}
    (args.output / 'composition-manifest.json').write_text(json.dumps({'files': pins,
        'rebuild_units': ['vk_exec_draw.c', 'vk_texture.c']}, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
