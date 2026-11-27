"""Record the original storage write on its exact independent native image."""

import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-effect-mapping-recheck'
PARENT_SHA = 'e813611ee59342f684236cf9cfd6bb879e5e02fd9ff222f0f0e4fde3aff0fd7f'
helpers = runpy.run_path(str(PARENT / 'compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))


def registry(text):
    text = replace(text, '    int preserve_stale) {\n', '    int preserve_stale, int opaque) {\n')
    text = replace(text, '    int valid = w && !r->stats.fail_closed && (whole || prior || first_physical);',
        '''    int valid = w && !r->stats.fail_closed && (opaque ? read_position_open(r, output) &&
                                               (!version || !version->version || version->birth == birth) :
                                               (whole || prior || first_physical));''')
    text = replace(text, '        const RcRegistryPosition initialized = whole ? output : (prior ? version->initialized : seed);',
        '''        const RcRegistryPosition initialized = opaque ? (RcRegistryPosition){0} :
            whole ? output : (prior ? version->initialized : seed);''')
    text = replace(text, 'whole, (RcRegistryPosition){0}, 0);', 'whole, (RcRegistryPosition){0}, 0, 0);')
    return replace(text, 'recording, 0, completed_seed, 1);\n}', '''recording, 0, completed_seed, 1, 0);
}

int rc_registry_native_storage_write_opaque(RcRegistry *r, RcRegistryImageBinding image, uint64_t birth,
    RcRegistryPosition output, RcRegistryNativeRecording recording) {
    return (output.ordinal & 1) &&
        native_attachment_write(r, image, birth, output, recording, 0, (RcRegistryPosition){0}, 1, 1);
}''')


def plane(text):
    text = replace(text, '                               int require_prepaid, VkImagePlane *out) {',
        '                               int storage, VkImagePlane *out) {')
    text = replace(text, '    int exact = hold->uses && hold->image == image->image && mapped.mapping;',
        '''    const int require_prepaid = storage && vk_native_compute_storage_prepaid_format(image->format);
    int exact = hold->uses && hold->image == image->image && mapped.mapping;''')
    text = replace(text, '    exact = exact && hold->plane.owner.id && hold->plane.topology == topology &&',
        '''    // The storage caller acquired this hold with the current exact mapping. This independent image
    // can own the original descriptor without advertising a current guest-byte projection.
    const int independent_storage = require_prepaid && !hold->pool_placement &&
        hold->storage_prepaid == COMPUTE_PROJECTION_OWNED;
    exact = exact && hold->plane.owner.id && (independent_storage || hold->plane.topology == topology) &&''')
    return replace(text, 'return native_plane_acquire(hold, original, image, vk_native_compute_storage_prepaid_format(image->format), out);',
        'return native_plane_acquire(hold, original, image, 1, out);')


def texture(text):
    text = replace(text, '''        const TexSlot *slot = &tslots[id];
        VkImagePlane plane;''', '''        const TexSlot *slot = &tslots[id];
        const uint64_t topology = vk_native_effect_topology();
        VkImagePlane plane;''')
    return replace(text, '''            if (vk_native_compute_storage_ready(&write,&prior,&seed))
                *out = (VkComputeStorageWrite){write,prior,seed,sinfo[id] >> 16};
            else decline = "predecessor";''', '''            if (!vk_native_compute_storage_ready(&write,&prior,&seed)) decline = "predecessor";
            else if (topology != vk_native_effect_topology()) decline = "mapping-changed-before-binding";
            else *out = (VkComputeStorageWrite){write,prior,seed,sinfo[id] >> 16,topology};''')


def storage_memory(text):
    text = replace(text, '''        p->topology == vk_native_effect_topology() && rc_registry_position_valid(hold->storage_output);''',
        '''        ((!hold->pool_placement && vk_native_compute_storage_prepaid_format(p->recipe.format)) ||
            p->topology == vk_native_effect_topology()) && rc_registry_position_valid(hold->storage_output);''')
    text = replace(text, '''    plat_rmutex_unlock(&cmd_lock);
    return ready;
}

int vk_native_compute_storage_issued''', '''    // A recorded store to this independent image can start a native version with unknown contents
    // outside the write. A real predecessor or completed initialization is required to certify those texels.
    ready |= !hold->pool_placement && vk_native_compute_storage_prepaid_format(write->plane.recipe.format);
    plat_rmutex_unlock(&cmd_lock);
    return ready;
}

int vk_native_compute_storage_issued''')
    text = replace(text, '''    const int self = hold->uses && !hold->retired && p->birth == write->plane.birth &&
        p->owner.id == write->plane.owner.id && p->topology == vk_native_effect_topology();''',
        '''    const uint64_t topology = vk_native_effect_topology();
    const int independent_storage = !hold->pool_placement && vk_native_compute_storage_prepaid_format(p->recipe.format);
    const int self = hold->uses && !hold->retired && p->birth == write->plane.birth &&
        p->owner.id == write->plane.owner.id && selected->topology == topology &&
        (independent_storage || p->topology == topology);''')
    return replace(text, '''        published = (matched_prior || matching_seed) &&
            resource_effects_image_emitted_intervals(image, &p->interval, &p->owner, 1, write->output, 0) &&
            rc_registry_native_storage_write(rc_registry_runtime(), plane_binding(hold), p->birth,
                                             write->output, recording, selected->completed_seed);''',
        '''        const int opaque = independent_storage && !selected->prior.version &&
            !rc_registry_position_valid(selected->completed_seed);
        if ((matched_prior || matching_seed || opaque) &&
            resource_effects_image_emitted_intervals(image, &p->interval, &p->owner, 1, write->output, 0)) {
            const RcRegistryImageBinding binding = plane_binding(hold);
            published = opaque ? rc_registry_native_storage_write_opaque(rc_registry_runtime(), binding, p->birth,
                                                                         write->output, recording) :
                rc_registry_native_storage_write(rc_registry_runtime(), binding, p->birth, write->output,
                                                 recording, selected->completed_seed);
        }''')


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    transforms = {'resource_core_registry.c': registry,
                  'vk_native_image_plane_memory.inc': plane, 'vk_compute_storage_texture.inc': texture,
                  'vk_compute_storage_memory.inc': storage_memory,
                  'resource_core_registry.h': lambda text: replace(text, 'int rc_registry_native_storage_cancel(', '''// Record the exact native write with no whole-image initialization guarantee.
int rc_registry_native_storage_write_opaque(RcRegistry *, RcRegistryImageBinding, uint64_t birth,
    RcRegistryPosition output, RcRegistryNativeRecording);
int rc_registry_native_storage_cancel('''),
                  'vk_native_image_plane.h': lambda text: replace(text, '    uint64_t registration;\n} VkComputeStorageWrite;',
                      '    uint64_t registration, topology;\n} VkComputeStorageWrite;')}
    payloads = {}
    with ZipFile(archive) as bundle:
        for filename, transform in transforms.items():
            name = 'runtime/' + filename
            raw = bundle.read(name)
            assert digest(raw) == effective[name]
            payloads[name] = transform(raw.decode()).encode()
    composition = {'parent_exe_sha256': PARENT_SHA, 'composer_sha256': digest(Path(__file__).read_bytes()),
                   'effective_lane_sha256': {name: digest(data) for name, data in payloads.items()}}
    token = digest(json.dumps(composition, sort_keys=True).encode())[:16]
    lane = HERE / 'integrated-inputs' / token
    for name, data in payloads.items():
        path = lane / 'lane' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.exists():
            assert path.read_bytes() == data
        else:
            path.write_bytes(data)
    write(lane / 'composition.json', composition)
    write(lane / 'lane.json', {'layout_changes': False, 'files': list(payloads)})

    recipe = (PARENT / 'build_candidate.py').read_text(encoding='utf8')
    settings = {'ORIGIN_PARENT': f'OUT.parent / {PARENT.name!r}', 'ORIGIN_SHA': repr(proof['sha256']),
                'ORIGIN_INPUT': repr(proof['input_manifest_sha256']), 'ORIGIN_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-39e2c2ac"\n',
        ''.join(f'{name} = {value}\n' for name, value in settings.items()) + 'BASELINE = OUT / "baseline-e813611e"\n')
    for old, new in [('with ZipFile(EFFECT_PARENT /', 'with ZipFile(ORIGIN_PARENT /'),
                     ('check_runnable(EFFECT_PARENT, EFFECT_SHA)', 'check_runnable(ORIGIN_PARENT, ORIGIN_SHA)'),
                     ('"exe_sha256": EFFECT_SHA, "inputs"', '"exe_sha256": ORIGIN_SHA, "inputs"'),
                     ('"parent_exe_sha256": EFFECT_SHA,', '"parent_exe_sha256": ORIGIN_SHA,'),
                     ('"parent": EFFECT_SHA,', '"parent": ORIGIN_SHA,'),
                     ('baseline {EFFECT_SHA[:8]}', 'baseline {ORIGIN_SHA[:8]}'),
                     ("NATIVE_UNITS = {'vk_exec.c', 'vk_exec_draw.c', 'vk_memory.c', 'vk_texture.c'}",
                      "NATIVE_UNITS = {'resource_core_registry.c', 'vk_exec_draw.c', 'vk_memory.c', 'vk_texture.c'}")]:
        recipe = replace(recipe, old, new)
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n',
        '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, ORIGIN_PARENT,
        ORIGIN_SHA, ORIGIN_INPUT, ORIGIN_ARCHIVE, EFFECT_SHA)
    control = previous["baseline_link_control"]
''')
    private = ''.join(f'    {name!r},\n' for name in payloads if not name.endswith('.c'))
    recipe = replace(recipe, 'NATIVE_PRIVATE = {\n', 'NATIVE_PRIVATE = {\n' + private)
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
