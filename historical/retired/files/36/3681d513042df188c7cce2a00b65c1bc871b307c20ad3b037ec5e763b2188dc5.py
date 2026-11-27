"""Keep the exact selected D32 transfer source in the original recording part."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-compute-part-residency'
PARENT_SHA = '4849956c867b8c8ef76a287469a0c3d28dcff03cda15a8eb5a85aac3c29120ec'
helpers = runpy.run_path(str(PARENT / 'compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))


def header(text):
    text = replace(text, '''int vk_native_placed_transfer_version(VkNativeImageHold *, const VkTexImage *, RcRegistryPosition,
                                      RcRegistryNativeAttachment *);''', '''int vk_native_placed_transfer_version(VkNativeImageHold *, const VkTexImage *, RcRegistryPosition,
    RcRegistryNativeAttachment *, const VkTexImage **opaque, VkImagePlane *);''')
    return replace(text, '''    VkImagePlane *, RcRegistryNativeAttachment *, uint64_t *read_part);\n\nvoid vk_native_placed_unknown_write_reason''',
        '''    VkImagePlane *, RcRegistryNativeAttachment *, uint64_t *read_part, int allow_opaque);\n\nvoid vk_native_placed_unknown_write_reason''')


def memory(text):
    text = replace(text, '''int vk_native_placed_transfer_version(VkNativeImageHold *hold, const VkTexImage *chosen, RcRegistryPosition read,
                                      RcRegistryNativeAttachment *version) {''',
        '''int vk_native_placed_transfer_version(VkNativeImageHold *hold, const VkTexImage *chosen, RcRegistryPosition read,
        RcRegistryNativeAttachment *version, const VkTexImage **opaque, VkImagePlane *plane) {''')
    return replace(text, '''    placed_lifecycle_copy(hold, read, shape, exact ? version : NULL);''', '''    placed_lifecycle_copy(hold, read, shape, exact ? version : NULL);
    // The caller already selected this image and retained its exact original allocation in this part.
    // Without a content version only that physical custody is available to the original copy.
    if (!exact && shape && opaque && rc_registry_position_open(rc_registry_runtime(), read)) {
        *plane = hold->plane;
        *opaque = &hold->immutable_plane_recipe;
    }''')


def texture(text):
    text = replace(text, '''        uint64_t fence, VkImagePlane *plane, RcRegistryNativeAttachment *version, uint64_t *read_part) {
    if (!texture || !chosen || !chosen->bound''',
        '''        uint64_t fence, VkImagePlane *plane, RcRegistryNativeAttachment *version, uint64_t *read_part,
        int allow_opaque) {
    if (!texture || !chosen || !chosen->bound''')
    text = replace(text, '''        if (hold && vk_native_placed_transfer_version(hold, chosen, at, version)) {''', '''        if (hold && vk_native_placed_transfer_version(hold, chosen, at, version,
                allow_opaque ? &selected : NULL, plane)) {''')
    return replace(text, '''                if (selected) *read_part = batch;
            }
        }
    }
    unlock();
    return selected;
}

void vk_texture_attachment_written''', '''            }
        }
        if (selected) *read_part = batch;
    }
    unlock();
    return selected;
}

void vk_texture_attachment_written''')


def xfer(text):
    text = replace(text, '    uint64_t physical_version;\n', '    uint64_t physical_version, custody_part;\n')
    text = replace(text, 'static NativeTransferSource transfer_source(const Sub *s, const p_copy_t2t *p, uint64_t fence) {',
        'static NativeTransferSource transfer_source(const Sub *s, const p_copy_t2t *p, uint64_t fence, int allow_opaque) {')
    text = replace(text, '''    RcRegistryNativeAttachment version;
    retained.image = s->img->bound ?
        vk_texture_placed_transfer_load(p->src, s->img, read, fence, &retained.plane, &version, &read_part) :''',
        '''    RcRegistryNativeAttachment version = {0};
    retained.image = s->img->bound ?
        vk_texture_placed_transfer_load(p->src, s->img, read, fence, &retained.plane, &version, &read_part, allow_opaque) :''')
    text = replace(text, '''    if (retained.image) {
        retained.physical_version = version.version;''', '''    if (retained.image && !version.version) {
        retained.custody_part = read_part;
    } else if (retained.image) {
        retained.physical_version = version.version;''')
    text = replace(text, '''            retained = transfer_source(&s, p, ex->fence);
            if (retained.image) {''', '''            const int whole_depth_placement = s.img->bound && !d.img->bound && s.img->format == VK_FORMAT_D32_SFLOAT &&
                !s.x && !s.y && !s.z && !d.x && !d.y && !d.z && s.w == s.img->width && s.h == s.img->height &&
                d.w == d.img->width && d.h == d.img->height;
            retained = transfer_source(&s, p, ex->fence, whole_depth_placement);
            if (retained.image && !retained.custody_part) {''')
    text = replace(text, '''            } else decline = "source-unproved";''', '''            } else if (!retained.image) decline = "source-unproved";''')
    text = replace(text, '''        VkImage input = output.native ? retained.image->image : s.img->image;''',
        '''        VkImage input = output.native || retained.custody_part ? retained.image->image : s.img->image;''')
    return replace(text, '''    if (owned) transfer_plane_receipt(&retained, &output, &s, &d, projected);''', '''    if (retained.custody_part && rt_knob("NATIVE_TRANSFER_TRACE", "0")) {
        static unsigned reports[2];
        const unsigned world = frame_step_world_us() >= 0;
        if (__atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) < 16) {
            const RcRegistryPosition at = vk_exec_resource_position();
            rt_log("resource-core transfer-custody issued copy=t2t world=%u scene=%llu ordinal=%llu part=%llu "
                   "source_image=%p source_birth=%llu source_owner=%llu source_mapping=%llu destination_image=%p "
                   "format=%u w=%u h=%u definedness=opaque", world, (unsigned long long)at.scene,
                   (unsigned long long)at.ordinal, (unsigned long long)retained.custody_part, (void *)retained.image->image,
                   (unsigned long long)retained.plane.birth, (unsigned long long)retained.plane.owner.id,
                   (unsigned long long)retained.plane.interval.mapping, (void *)d.img->image,
                   (unsigned)d.img->format, d.w, d.h);
        }
    }
    if (owned) transfer_plane_receipt(&retained, &output, &s, &d, projected);''')


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    transforms = {'vk_native_image_plane.h': header, 'vk_native_image_plane_memory.inc': memory,
                  'vk_texture_uses.h': texture, 'vk_exec_xfer.c': xfer}
    payloads = {}
    with ZipFile(archive) as bundle:
        for filename, transform in transforms.items():
            name = 'runtime/' + filename
            raw = bundle.read(name) if name in bundle.namelist() else (PARENT / 'baseline-79fab347' / name).read_bytes()
            assert digest(raw) == effective[name]
            payloads[name] = transform(raw.decode()).encode()
    composition = {'parent_exe_sha256': PARENT_SHA, 'composer_sha256': digest(Path(__file__).read_bytes()),
                   'effective_lane_sha256': {name: digest(data) for name, data in payloads.items()}}
    lane = HERE / 'integrated-inputs' / digest(json.dumps(composition, sort_keys=True).encode())[:16]
    for name, raw in payloads.items():
        path = lane / 'lane' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.exists():
            assert path.read_bytes() == raw
        else:
            path.write_bytes(raw)
    write(lane / 'composition.json', composition)
    write(lane / 'lane.json', {'layout_changes': False, 'files': list(payloads)})
    recipe = (PARENT / 'build_candidate.py').read_text(encoding='utf8')
    settings = {'CUSTODY_PARENT': f'OUT.parent / {PARENT.name!r}', 'CUSTODY_SHA': repr(proof['sha256']),
                'CUSTODY_INPUT': repr(proof['input_manifest_sha256']), 'CUSTODY_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-79fab347"\n',
        ''.join(f'{name} = {value}\n' for name, value in settings.items()) + 'BASELINE = OUT / "baseline-4849956c"\n')
    for old, new in [('with ZipFile(PART_PARENT /', 'with ZipFile(CUSTODY_PARENT /'),
                     ('check_runnable(PART_PARENT, PART_SHA)', 'check_runnable(CUSTODY_PARENT, CUSTODY_SHA)'),
                     ('"exe_sha256": PART_SHA, "inputs"', '"exe_sha256": CUSTODY_SHA, "inputs"'),
                     ('"parent_exe_sha256": PART_SHA,', '"parent_exe_sha256": CUSTODY_SHA,'),
                     ('"parent": PART_SHA,', '"parent": CUSTODY_SHA,'),
                     ('baseline {PART_SHA[:8]}', 'baseline {CUSTODY_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_exec_draw.c', 'vk_pipeline.c'}", "NATIVE_UNITS = {'vk_exec_xfer.c', 'vk_memory.c', 'vk_texture.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n', '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, CUSTODY_PARENT,
        CUSTODY_SHA, CUSTODY_INPUT, CUSTODY_ARCHIVE, PART_SHA)
    control = previous["baseline_link_control"]
''')
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
