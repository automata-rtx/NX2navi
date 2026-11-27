"""Recheck original output mappings when the pool generation advances before recording."""

import json
from pathlib import Path
import re
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-storage-write-selection'
PARENT_SHA = '39e2c2ac4ba3bf253cde92ab732b295eabd2666d7f3dd99c7077deb132212a66'
helpers = runpy.run_path(str(PARENT / 'compose.py'))
digest, read, replace, write = (helpers[name] for name in ('digest', 'read', 'replace', 'write'))


def header(text):
    return replace(text, '''typedef struct {
    uint64_t topology;
    VkNativeEffectExtent extents''', '''enum { VK_NATIVE_EFFECT_ORIGINS = 12 };
typedef struct {
    uint64_t address, bytes;
    VkImage image;
    uint32_t slot;
    RcRegistryWriterKind kind;
    unsigned role;
} VkNativeEffectOrigin;

typedef struct {
    VkNativeEffectOrigin items[VK_NATIVE_EFFECT_ORIGINS];
    uint32_t count;
    int overflow;
} VkNativeEffectOrigins;

typedef struct {
    VkNativeEffectOrigins *origins;
    uint64_t topology;
    VkNativeEffectExtent extents''')


def collect(text):
    return replace(text, '''    VkNativeEffectSet native_effects = {.topology = vk_native_effect_topology(), .observed_opcode = opcode};''',
        '''    VkNativeEffectOrigins origins = {.count = 0};
    VkNativeEffectSet native_effects = {.origins = &origins, .topology = vk_native_effect_topology(),
                                       .observed_opcode = opcode};''')


def memory(text):
    return replace(text, '''    if (set->unknown || !size) return;
    if (size > UINT64_MAX - addr''', '''    if (set->unknown || !size) return;
    // Remember the authored addresses, including writes that have no projection at declaration.
    VkNativeEffectOrigins *origins = set->origins;
    if (origins) {
        if (origins->count == VK_NATIVE_EFFECT_ORIGINS) origins->overflow = 1;
        else origins->items[origins->count++] = (VkNativeEffectOrigin){addr, size, image, slot, kind, role};
    }
    if (size > UINT64_MAX - addr''')


def history(text):
    text = replace(text, '''static struct {
    uint64_t epoch, ordinal;
    VkNativeEffectSet effects;
} native_effect_history''', '''static uint64_t native_effect_publication;
typedef struct {
    uint64_t epoch, ordinal, publication;
    VkNativeEffectSet effects;
    VkNativeEffectOrigins origins;
} NativeEffectDeclaration;
static NativeEffectDeclaration native_effect_history''')
    text = replace(text, '''        native_effect_history[slot].epoch = native_effect_epoch;
        native_effect_history[slot].ordinal = output.ordinal;
        native_effect_history[slot].effects = *effects;''', '''        NativeEffectDeclaration *declaration = &native_effect_history[slot];
        declaration->epoch = native_effect_epoch;
        declaration->ordinal = output.ordinal;
        declaration->publication = ++native_effect_publication;
        declaration->effects = *effects;
        declaration->effects.origins = NULL;
        const VkNativeEffectOrigins *origins = effects->origins;
        declaration->origins.count = origins && !origins->overflow ? origins->count : 0;
        if (declaration->origins.count) memcpy(declaration->origins.items, origins->items,
            declaration->origins.count * sizeof origins->items[0]);''')
    first = text.index('const char *vk_native_effect_plane_decline(')
    end = text.index('\nint vk_native_effect_plane_check(', first)
    return text[:first] + '''static int native_effect_extents_equal(const VkNativeEffectSet *a, const VkNativeEffectSet *b) {
    if (a->count != b->count) return 0;
    unsigned matched = 0;
    for (uint32_t i = 0; i < a->count; ++i) {
        const VkNativeEffectExtent *x = &a->extents[i];
        uint32_t j = 0;
        for (; j < b->count; ++j) {
            const VkNativeEffectExtent *y = &b->extents[j];
            if (!(matched & (1u << j)) && x->image == y->image && x->slot == y->slot &&
                x->address == y->address && x->mapping == y->mapping && x->kind == y->kind &&
                x->observed_roles == y->observed_roles && rc_range_equal(x->range, y->range)) break;
        }
        if (j == b->count) return 0;
        matched |= 1u << j;
    }
    return 1;
}

static uint64_t native_effect_recheck(const VkNativeEffectSet *declared, const VkNativeEffectOrigins *origins) {
    VkNativeEffectSet current = {.topology = vk_native_effect_topology()};
    for (uint32_t i = 0; i < origins->count && !current.unknown; ++i) {
        const VkNativeEffectOrigin *origin = &origins->items[i];
        vk_native_effect_note_typed(&current, origin->address, origin->bytes, origin->image,
                                    origin->slot, origin->kind, origin->role);
    }
    return !current.unknown && current.topology == vk_native_effect_topology() &&
        native_effect_extents_equal(declared, &current) ? current.topology : 0;
}

static const char *native_effect_plane_match(const VkNativeEffectSet *set, RcInterval mapped) {
    int found = 0;
    for (uint32_t i = 0; i < set->count; ++i) {
        const VkNativeEffectExtent *e = &set->extents[i];
        if (!rc_range_overlap(e->range, mapped.range)) continue;
        if (found || e->kind != RC_REGISTRY_IMAGE || e->mapping != mapped.mapping || e->address != mapped.address ||
            !rc_range_equal(e->range, mapped.range)) return "effect-competing-extent";
        found = 1;
    }
    return found ? NULL : "effect-declaration-missing";
}

static int native_effect_at(const NativeEffectDeclaration *declaration, RcRegistryPosition output) {
    return output.scene == native_effect_scene && native_effect_poison != native_effect_epoch &&
        declaration->epoch == native_effect_epoch && declaration->ordinal == output.ordinal;
}

const char *vk_native_effect_plane_decline(RcInterval mapped, RcRegistryPosition output) {
    if (!mapped.mapping || !(output.ordinal & 1) || !rc_registry_position_open(rc_registry_runtime(), output))
        return "effect-cut";
    plat_mutex_lock(&native_effect_lock);
    const NativeEffectDeclaration *declaration = &native_effect_history[(output.ordinal / 2) % NATIVE_EFFECT_HISTORY];
    const VkNativeEffectSet *set = &declaration->effects;
    const char *reason = !native_effect_at(declaration, output) ? "effect-history" :
        set->unknown ? "effect-opaque" : native_effect_plane_match(set, mapped);
    if (!reason && set->topology != vk_native_effect_topology()) {
        reason = "effect-topology";
        if (declaration->origins.count) {
            const uint64_t publication = declaration->publication;
            const VkNativeEffectSet saved = *set;
            VkNativeEffectOrigins origins = {.count = declaration->origins.count};
            memcpy(origins.items, declaration->origins.items, origins.count * sizeof origins.items[0]);
            plat_mutex_unlock(&native_effect_lock);

            // Compare the entire authored inventory at one pool generation. Keep the published declaration
            // immutable so range readers and the registry still see the original ordered effects.
            const uint64_t topology = native_effect_recheck(&saved, &origins);
            const int open = rc_registry_position_open(rc_registry_runtime(), output);

            plat_mutex_lock(&native_effect_lock);
            if (!open) reason = "effect-cut";
            else if (!native_effect_at(declaration, output) || publication != declaration->publication)
                reason = "effect-history";
            else if (set->unknown) reason = "effect-opaque";
            else if (topology && topology == vk_native_effect_topology()) reason = NULL;
            if (!reason && rt_knob("PLACED_LIFECYCLE_TRACE", "0")) {
                static unsigned reports[2];
                const unsigned world = frame_step_world_us() >= 0;
                if (__atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) < 12)
                    rt_log("resource-core placed-lifecycle mapping-rechecked world=%u scene=%llu ordinal=%llu "
                           "origins=%u prior_topology=%llu topology=%llu", world, (unsigned long long)output.scene,
                           (unsigned long long)output.ordinal, origins.count, (unsigned long long)saved.topology,
                           (unsigned long long)topology);
            }
        }
    }
    plat_mutex_unlock(&native_effect_lock);
    return reason;
}
''' + text[end:]


def compute(text):
    return replace(text, '''        ready = hold && (entry->pub.bound ? vk_native_placed_plane_prepare(hold,&slot->t,&entry->pub,&plane) :
                     vk_native_compute_storage_plane_acquire(hold,&slot->t,&entry->pub,&plane)) &&
            vk_native_effect_plane_check(plane.interval, output) &&
            resource_effects_image_prepare_intervals((uint64_t)(uintptr_t)image,&plane.interval,1);
        if (ready) {
            VkImagePlaneWrite write = {.plane=plane,.native=hold,.output=output,.batch=batch,.preserves=1};
            RcRegistryNativeAttachment prior;
            RcRegistryPosition seed;
            ready = vk_native_compute_storage_ready(&write,&prior,&seed);
            if (ready) *out = (VkComputeStorageWrite){write,prior,seed,sinfo[id] >> 16};
        }''', '''        const int acquired = hold && (entry->pub.bound ? vk_native_placed_plane_prepare(hold,&slot->t,&entry->pub,&plane) :
                     vk_native_compute_storage_plane_acquire(hold,&slot->t,&entry->pub,&plane));
        const char *decline = acquired ? vk_native_effect_plane_decline(plane.interval, output) : "image-plane";
        if (!decline && !resource_effects_image_prepare_intervals((uint64_t)(uintptr_t)image,&plane.interval,1))
            decline = "registry-declaration";
        if (!decline) {
            VkImagePlaneWrite write = {.plane=plane,.native=hold,.output=output,.batch=batch,.preserves=1};
            RcRegistryNativeAttachment prior;
            RcRegistryPosition seed;
            if (vk_native_compute_storage_ready(&write,&prior,&seed))
                *out = (VkComputeStorageWrite){write,prior,seed,sinfo[id] >> 16};
            else decline = "predecessor";
        }
        ready = decline == NULL;
        if (decline && rt_knob("COMPUTE_STORAGE_TRACE", "0")) {
            static unsigned reports[2];
            const unsigned world = frame_step_world_us() >= 0;
            if (__atomic_fetch_add(&reports[world], 1, __ATOMIC_RELAXED) < 12)
                rt_log("resource-core compute-storage declined world=%u scene=%llu ordinal=%llu image=%p "
                       "format=%u reason=%s", world, (unsigned long long)output.scene,
                       (unsigned long long)output.ordinal, (void *)image, (unsigned)format, decline);
        }''')


def compose():
    proof = read(PARENT / 'verified-build.json')
    manifest = PARENT / 'input-manifest.json'
    archive = PARENT / 'source-overlay.zip'
    assert proof['sha256'] == PARENT_SHA and digest(manifest.read_bytes()) == proof['input_manifest_sha256']
    assert digest(archive.read_bytes()) == proof['archive_sha256']
    effective = read(manifest)['effective_source_inputs']
    transforms = {'vk_native_effects.h': header, 'vk_exec_draw.c': collect, 'vk_memory.c': memory,
                  'vk_native_effect_history.inc': history, 'vk_compute_storage_texture.inc': compute}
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
    settings = {'EFFECT_PARENT': f'OUT.parent / {PARENT.name!r}', 'EFFECT_SHA': repr(proof['sha256']),
                'EFFECT_INPUT': repr(proof['input_manifest_sha256']), 'EFFECT_ARCHIVE': repr(proof['archive_sha256'])}
    recipe = replace(recipe, 'BASELINE = OUT / "baseline-3aa5129b"\n',
        ''.join(f'{name} = {value}\n' for name, value in settings.items()) + 'BASELINE = OUT / "baseline-39e2c2ac"\n')
    recipe = replace(recipe, 'with ZipFile(STORAGE_PARENT / "source-overlay.zip") as archive:',
        'with ZipFile(EFFECT_PARENT / "source-overlay.zip") as archive:')
    recipe = replace(recipe, 'check_runnable(STORAGE_PARENT, STORAGE_SHA)', 'check_runnable(EFFECT_PARENT, EFFECT_SHA)')
    recipe = replace(recipe, '"exe_sha256": STORAGE_SHA, "inputs": expected', '"exe_sha256": EFFECT_SHA, "inputs": expected')
    recipe = replace(recipe, '"parent_exe_sha256": STORAGE_SHA,', '"parent_exe_sha256": EFFECT_SHA,')
    recipe = replace(recipe, '"parent": STORAGE_SHA,', '"parent": EFFECT_SHA,')
    recipe = replace(recipe, 'baseline {STORAGE_SHA[:8]}', 'baseline {EFFECT_SHA[:8]}')
    recipe = replace(recipe, '    control = previous["baseline_link_control"]\n',
        '''    previous, ordered, linked = verify_previous(hybrid, linked, ordered, EFFECT_PARENT,
        EFFECT_SHA, EFFECT_INPUT, EFFECT_ARCHIVE, STORAGE_SHA)
    control = previous["baseline_link_control"]
''')
    recipe = re.sub(r'^NATIVE_UNITS = .*$',
        "NATIVE_UNITS = {'vk_exec.c', 'vk_exec_draw.c', 'vk_memory.c', 'vk_texture.c'}", recipe, flags=re.M, count=1)
    private = ''.join(f'    {name!r},\n' for name in payloads if not name.endswith('.c'))
    recipe = replace(recipe, 'NATIVE_PRIVATE = {\n', 'NATIVE_PRIVATE = {\n' + private)
    write_builder = runpy.run_path(str(HERE.parents[1] / 'tools/normal_build_postlink.py'))['write_normal_builder']
    write_builder(HERE / 'build_candidate.py', recipe)
    print(lane)


if __name__ == '__main__':
    compose()
