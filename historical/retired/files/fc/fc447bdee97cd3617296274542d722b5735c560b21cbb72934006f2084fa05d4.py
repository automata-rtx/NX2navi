"""Compose direct volume sampling and ordered flat copies on exact renderer inputs."""
import argparse
from hashlib import sha256
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent


def replace(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)


def texture(text):
    text = replace(text, '    uint64_t revision;\n    uint32_t upload, layer;', '''    uint64_t revision, command, source_serial, source_owner;
    struct TextureEffectPart *part;
    TextureMaterial *material;
    struct Tex *entry;
    struct TextureFlat3D *resident_prev, *resident_next;
    uint32_t upload, layer;''')
    text = replace(text, 'static void flat3d_retire(TextureFlat3D *copy) {',
        '''static Tex *volume_image_entry(const VkTexImage *image);
static int flat3d_usable(const TextureFlat3D *copy, RcRegistryPosition position);
static int flat3d_adopt(Tex *source, TextureFlat3D *copy, const VkImageCreateInfo *ci);
static int flat3d_release_owner(TextureFlat3D *copy);
static uint64_t flat3d_reclaim(uint64_t wanted);

static void flat3d_retire(TextureFlat3D *copy) {''')
    text = replace(text, '''    vk_exec_image_gone(copy->image.image);
    vk_defer_image(copy->image.image, copy->allocation);''', '''    if (!flat3d_release_owner(copy)) {
        vk_exec_image_gone(copy->image.image);
        vk_defer_image(copy->image.image, copy->allocation);
    }''')
    text = replace(text, '    if (copy->image.gone || copy->source != source->pub.image || copy->upload != source->n_up) return 0;',
        '''    if (copy->image.gone || copy->source != source->pub.image || copy->source_serial != source->t.serial ||
        copy->upload != source->n_up || !flat3d_usable(copy, position)) return 0;''')
    text = replace(text, '''    Tex *e = nvn_hm_get(&by_addr, &img->addr);
    while (e && (e->pub.image != img->image || e->pub.gone)) e = e->next_at;
    if (!e) return NULL;
    RcRegistryPosition position = vk_exec_resource_position();
    TextureFlat3D **link''', '''    Tex *e = volume_image_entry(img);
    if (!e) return NULL;
    RcRegistryPosition position = vk_exec_resource_position();
    TextureFlat3D **link''')
    text = replace(text, '''    VkTexImage *f = &copy->image;
    f->type''', '''    if (!flat3d_adopt(e, copy, &ci)) {
        resource_core_vma_destroy_image(vk_ctx()->vma, copy->image.image, copy->allocation);
        free(copy);
        if (required) tex_deferred = 1;
        return NULL;
    }
    VkTexImage *f = &copy->image;
    f->type''')
    text = replace(text, '    if (old && flat3d_current(e, old, position, ordered_cb || required != 1)) return &old->image;',
        '''    if (old && flat3d_current(e, old, position, ordered_cb || required != 1)) {
        if (old->material) texture_material_note_use(old->material, vk_exec_recording_fence(), submit_epoch);
        return &old->image;
    }''')
    text = replace(text, 'static int source_spans_init(Tex *e) {', '''static int texture_cpu_volume_shape(const Tex *e) {
    return e->pub.type == VK_IMAGE_TYPE_3D && e->pub.view_type == VK_IMAGE_VIEW_TYPE_3D &&
        e->t.d.target == NVN_TEXTURE_TARGET_3D && e->pub.depth == e->t.d.depth && e->pub.depth &&
        e->pub.layers == 1 && e->t.L.layers == 1 && !nvn_tex_is_linear(&e->t.d) &&
        e->pub.aspect == VK_IMAGE_ASPECT_COLOR_BIT && !e->f.astc_bw && !e->f.expand_rgb &&
        e->pub.format == e->f.ideal;
}

static int source_spans_init(Tex *e) {''')
    text = replace(text, '        e->pub.type != VK_IMAGE_TYPE_2D || e->pub.samples != 1 || !e->pub.levels || !e->pub.layers ||',
        '        (e->pub.type != VK_IMAGE_TYPE_2D && !texture_cpu_volume_shape(e)) ||\n'
        '        e->pub.samples != 1 || !e->pub.levels || !e->pub.layers ||')
    return replace(text, '#include "vk_texture_uses.h"', '#include "vk_texture_uses.h"\n#include "volume_provider.inc"')


def source(text):
    text = replace(text, '    static uint8_t counts[6][CPU_SAMPLE_REASON_COUNT];',
        '    static uint8_t counts[7][CPU_SAMPLE_REASON_COUNT];')
    text = replace(text, '    unsigned sample_class = read->segmented ? 5 :',
        '    unsigned sample_class = read->volume ? 6 : read->segmented ? 5 :')
    text = replace(text, '    int array = d->target == NVN_TEXTURE_TARGET_2D_ARRAY;',
        '    int array = d->target == NVN_TEXTURE_TARGET_2D_ARRAY;\n    int volume = d->target == NVN_TEXTURE_TARGET_3D;')
    text = replace(text, '''        (!array && d->target != NVN_TEXTURE_TARGET_2D) || !d->width || !d->height || d->samples > 1 ||
        (array ? layers < 2 || d->depth != layers : layers != 1 || d->depth > 1) ||''',
        '''        (!array && !volume && d->target != NVN_TEXTURE_TARGET_2D) || !d->width || !d->height || d->samples > 1 ||
        (array ? layers < 2 || d->depth != layers : layers != 1 || (volume ? !d->depth : d->depth > 1)) ||''')
    text = replace(text, '        ((levels > 1 || layers > 1) && nvn_tex_is_linear(d)) ||',
        '        ((levels > 1 || layers > 1 || volume) && nvn_tex_is_linear(d)) ||')
    text = replace(text, '        if (native.vk == native.ideal) return 0;', '        if (volume || native.vk == native.ideal) return 0;')
    text = replace(text, '    int array_view = (type & 0x100) != 0;', '''    int volume = slot->t.d.target == NVN_TEXTURE_TARGET_3D;
    if ((type == 4) != volume) return 0;
    int array_view = (type & 0x100) != 0;''')
    text = replace(text, '    read->astc_policy = slot->cpu_sample_astc_policy;', '''    read->astc_policy = slot->cpu_sample_astc_policy;
    read->volume = slot->t.d.target == NVN_TEXTURE_TARGET_3D;
    read->depth = read->volume ? slot->t.d.depth : 1;''')
    text = replace(text, '    if (read->astc_policy && vk_exec_turn_due()) goto deferred;',
        '    if ((read->astc_policy || read->volume) && vk_exec_turn_due()) goto deferred;')
    text = replace(text, '        entry->pub.height != read->height || entry->pub.layers != read->layers || entry->pub.samples != 1 || entry->pub.skip ||',
        '''        entry->pub.height != read->height || entry->pub.layers != read->layers || entry->pub.samples != 1 || entry->pub.skip ||
        (read->volume ? !texture_cpu_volume_shape(entry) || entry->pub.depth != read->depth :
                        entry->pub.type != VK_IMAGE_TYPE_2D) ||''')
    text = replace(text, 'if (replace && !read->astc_policy && (!entry->alloc || !cpu_sample_replace_raw(entry, NULL)))',
        'if (replace && !read->astc_policy && !read->volume && (!entry->alloc || !cpu_sample_replace_raw(entry, NULL)))')
    text = replace(text, '    if (!read->astc_policy) {\n        upload(entry, NULL, 0, observation);',
        '    if (!read->astc_policy && !read->volume) {\n        upload(entry, NULL, 0, observation);')
    text = replace(text, 'static int cpu_sample_reuse_provider(const VkCpuSampleRead *read, const MaterialSource *provider, int source_state) {',
        '''static int cpu_sample_volume_bytes_match(const Tex *entry, const VkCpuSampleRead *read, const MaterialSource *provider,
                                         const TextureSourceObservation *observation, const TextureSourceAuthority *authority) {
    if (!mem_read_hold(read->address, read->size)) return 0;
    int match = mem_mapping_range_unchanged(read->address, read->size, read->mapping) &&
        mem_protection_range_unchanged(read->address, read->size, read->protection) &&
        !memcmp(provider->bytes, (const void *)(uintptr_t)read->address, (size_t)read->size);
    mem_read_release();
    // There was an uncertain observation since detachment. A byte match must be paired with the
    // same tracked range and ordered permission before it can reattach the historical provider.
    TextureSourceObservation checked;
    return match && vk_mem_observe_subresources(read->address, read->size, &observation->stamp, submit_epoch,
        entry->source_spans, entry->source_count, &checked) == TEX_SOURCE_CLEAN &&
        cpu_sample_read_permitted(read, &authority->ordered);
}

static int cpu_sample_reuse_provider(const VkCpuSampleRead *read, const MaterialSource *provider, int source_state) {''')
    text = replace(text, '    if (read->exact_block) return provider;\n    // Eviction clears the resident',
        '''    if (read->exact_block) return provider;
    // A detached volume may compare its retained original against a fresh, authorized observation.
    // A new registration or tiled recipe cannot inherit the previous volume's payload.
    if (read->volume && !material->resident.image && !entry->pub.image && provider->bytes &&
        provider->recipe.serial == read->serial &&
        mem_mapping_range_unchanged(read->address, read->size, provider->stamp.mapping) &&
        mem_protection_range_unchanged(read->address, read->size, provider->stamp.protection) &&
        !memcmp(&provider->recipe.d, &entry->t.d, sizeof entry->t.d) &&
        provider->recipe.has_layout == entry->t.has_layout &&
        !memcmp(provider->recipe.layout, entry->t.layout, sizeof entry->t.layout)) return provider;
    // Eviction clears the resident''')
    text = replace(text, '    if (!cpu_sample_reuse_provider(read, provider, source_state)) {',
        '''    int detached_volume = read->volume && provider && !material->resident.image;
    int reuse_provider = detached_volume ? cpu_sample_volume_bytes_match(entry, read, provider, &observation, &authority) :
        cpu_sample_reuse_provider(read, provider, source_state);
    if (!reuse_provider) {''')
    text = replace(text, '''            if (!content_restore_mode(entry, material, stamp, read->astc_policy ? &refusal : NULL)) {
                if (!read->astc_policy || !cpu_sample_retry_restore(&entry, &frozen, material, read, &refusal))''',
        '''            int exact_retry = read->astc_policy || read->volume;
            if (!content_restore_mode(entry, material, stamp, exact_retry ? &refusal : NULL)) {
                if (!exact_retry || !cpu_sample_retry_restore(&entry, &frozen, material, read, &refusal))''')
    text = replace(text, '''    cpu_sample_detached_dispose(&frozen);
    if (read->astc_policy) {''', '''    cpu_sample_detached_dispose(&frozen);
    if (read->astc_policy || read->volume) {''')
    return text


def cpu_header(text):
    text = replace(text, 'uint32_t format, nvn_format, width, height, levels, layers;',
        'uint32_t format, nvn_format, width, height, depth, levels, layers;')
    text = replace(text, '    uint8_t segmented;', '    uint8_t segmented, volume;')
    return replace(text, 'return type == 3 || type == (3 | 0x100); }', '''return type == 3 || type == (3 | 0x100) || type == 4; }

enum { VK_VOLUME_COMPAT, VK_VOLUME_CPU, VK_VOLUME_NATIVE, VK_VOLUME_DERIVED };
typedef struct {
    RcRegistryPosition produced;
    uint64_t serial, owner, input, bytes, writer, revision;
    uint32_t layer, nvn_format;
    uint8_t kind, mirrored, gpu_owned, bound;
} VkTextureVolumeOrigin;

VkTextureVolumeOrigin vk_texture_volume_bind_locked(const VkTexImage *source, const VkTexImage *selected,
                                                    uint32_t layer, int retain);''')


def cpu_draw(text):
    text = replace(text, 'if (sample->read.astc_policy || draw->table_retry)',
        'if (sample->read.astc_policy || sample->read.volume || draw->table_retry)')
    text = replace(text, 'ASTC_SEGMENTS_BC3, ASTC_SEGMENTS_BC1, CLASSES,', 'ASTC_SEGMENTS_BC3, ASTC_SEGMENTS_BC1, VOLUME, CLASSES,')
    text = replace(text, '"converted-astc-array", "converted-astc-array", "converted-astc-stripes", "converted-astc-stripes"',
        '"converted-astc-array", "converted-astc-array", "converted-astc-stripes", "converted-astc-stripes", "native-volume"')
    return replace(text, '        if (read->segmented) c =', '        if (read->volume) c = VOLUME;\n        else if (read->segmented) c =')


def content(text):
    text = replace(text, '        e->f.depth || e->f.stencil || e->pub.samples != 1 || e->pub.type != VK_IMAGE_TYPE_2D ||',
        '''        e->f.depth || e->f.stencil || e->pub.samples != 1 ||
        (e->pub.type != VK_IMAGE_TYPE_2D && !texture_cpu_volume_shape(e)) ||''')
    text = replace(text, '    if (refusal && !material_astc_representation(m, p, material_astc_policy(&p->format))) return 0;',
        '''    if (refusal && p->recipe.d.target != NVN_TEXTURE_TARGET_3D &&
        !material_astc_representation(m, p, material_astc_policy(&p->format))) return 0;''')
    return replace(text, '    return freed;\n}\nstatic void content_shutdown(void) {',
        '''    if (live && freed < wanted) freed += flat3d_reclaim(wanted - freed);
    return freed;
}
static void content_shutdown(void) {''')


def draw(text):
    text = replace(text, '        int derived;\n    } volume_candidates[8], volume_selected[2];',
        '        VkTextureVolumeOrigin origin;\n        int derived;\n    } volume_candidates[8], volume_selected[2];')
    text = replace(text, '    if (found) {\n        if (!storage && vt == VK_IMAGE_VIEW_TYPE_3D) volume_observer_note(ex, volume_source, img, found, vf);',
        '''    if (found) {
        if (!storage && vt == VK_IMAGE_VIEW_TYPE_3D && (required || volume_observer_on())) {
            VkTextureVolumeOrigin origin = vk_texture_volume_bind_locked(volume_source, img,
                hv && v->set_layers ? v->min_layer : 0, required && !flat3d_pool_consuming);
            volume_observer_note(ex, volume_source, img, found, vf, &origin);
        }''')
    text = replace(text, '    if (!storage && vt == VK_IMAGE_VIEW_TYPE_3D) volume_observer_note(ex, volume_source, img, view, vf);',
        '''    if (!storage && vt == VK_IMAGE_VIEW_TYPE_3D && (required || volume_observer_on())) {
        VkTextureVolumeOrigin origin = vk_texture_volume_bind_locked(volume_source, img,
            hv && v->set_layers ? v->min_layer : 0, required && !flat3d_pool_consuming);
        volume_observer_note(ex, volume_source, img, view, vf, &origin);
    }''')
    return text


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('parent_runtime', type=Path)
    parser.add_argument('--output', type=Path, default=HERE / 'lane')
    args = parser.parse_args()
    runtime = args.output / 'runtime'
    runtime.mkdir(parents=True, exist_ok=True)
    edits = {'vk_texture.c': texture, 'vk_cpu_sample_source.inc': source, 'vk_cpu_sample.h': cpu_header,
             'vk_cpu_sample_draw.inc': cpu_draw, 'vk_texture_content.h': content, 'vk_exec_draw.c': draw}
    records = {}
    for name, edit in edits.items():
        before = (args.parent_runtime / name).read_bytes()
        after = edit(before.decode('utf-8')).encode('utf-8')
        (runtime / name).write_bytes(after)
        records[f'runtime/{name}'] = {'parent': sha256(before).hexdigest(), 'candidate': sha256(after).hexdigest()}
    for name in ('volume_observer.inc', 'volume_provider.inc'):
        after = (HERE / name).read_bytes()
        (runtime / name).write_bytes(after)
        records[f'runtime/{name}'] = {'candidate': sha256(after).hexdigest()}
        parent = args.parent_runtime / name
        if parent.exists():
            records[f'runtime/{name}']['parent'] = sha256(parent.read_bytes()).hexdigest()
    manifest = {'files': records, 'rebuild_units': ['vk_texture.c', 'vk_exec_draw.c']}
    (args.output / 'composition-manifest.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
