from pathlib import Path
from hashlib import sha256
from difflib import unified_diff
import json

stage=Path('build/private-sample-selection')
changes={
'runtime/texture_resource.h':[
    ('''VkTextureSampleStatus vk_texture_resolve_sample_locked(int logical, unsigned flags, VkTextureSample *out);''',
'''VkTextureSampleStatus vk_texture_resolve_sample_locked(int logical, unsigned flags, VkTextureSample *out);
// Peek through the selected registration scope and query its exact current provider under the same lock.
// Historical material still enters ordered acquisition. No provider may be created or adopted here.
VkTextureSampleStatus vk_texture_select_sample_locked(int logical, unsigned flags, VkTextureSample *out);''')],
'runtime/vk_texture.c':[
    ('''VkTextureSampleStatus vk_texture_sample_prepare_locked(int id, VkTextureSample *out) {''',
'''VkTextureSampleStatus vk_texture_select_sample_locked(int logical, unsigned flags, VkTextureSample *out) {
    const TextureRegistration *history;
    int native;
    int historical = texture_registration_resolve(logical, &history, &native);
    VkTextureSampleStatus status = VK_TEXTURE_SAMPLE_FALLBACK;
    *out = (VkTextureSample){.native_slot = native, .historical = historical};
    if (historical == VK_TEXTURE_REGISTRATION_GONE) return VK_TEXTURE_SAMPLE_GONE;
    if (historical == VK_TEXTURE_REGISTRATION_ABSENT || (!historical && native < 0)) return VK_TEXTURE_SAMPLE_ABSENT;
    if (!historical && !(flags & VK_TEXTURE_READ_FORCE_COMPAT)) {
        status = vk_texture_sample_query_locked(native, out);
        out->native_slot = native;
    }
    return status;
}

VkTextureSampleStatus vk_texture_sample_prepare_locked(int id, VkTextureSample *out) {''')],
'runtime/vk_exec_draw.c':[
    ('''static VkTextureSampleStatus graphics_sample_query_locked(int native, VkTextureSample *sample) {
    VkTextureSampleStatus status = vk_texture_sample_query_locked(native, sample);
    // The read-only provider fills the image and view. Keep the same exact native slot as the lookup.
    if (status == VK_TEXTURE_SAMPLE_READY) sample->native_slot = native;
    return status;
}

''',
'''static VkTextureSampleStatus graphics_select_sample_locked(int logical, unsigned flags, VkTextureSample *sample,
    VkTextureAliasRead **alias, VkTexImage *alias_shape) {
    VkTextureSampleStatus status = vk_texture_select_sample_locked(logical, flags, sample);
    // This exact private upload has already proved its source. An alias probe could only rediscover it.
    if (status == VK_TEXTURE_SAMPLE_ABSENT || sample->historical ||
        (status == VK_TEXTURE_SAMPLE_READY && sample->canonical)) return status;
    int composed = vk_texture_alias_sample_capture_locked(logical, alias, sample, alias_shape, 0);
    if (composed < 0) return VK_TEXTURE_SAMPLE_UNAVAILABLE;
    return composed > 0 ? VK_TEXTURE_SAMPLE_READY : status;
}

'''),
    ('''                VkTextureSample sample = {0};
                int historical = vk_texture_registration_expected_locked(logical, NULL);
                int native = registered_slot_locked(logical);
                if (!restoring && (historical == VK_TEXTURE_REGISTRATION_ABSENT || (!historical && native < 0)))
                    continue;
                VkTextureAliasRead *alias = NULL;
                VkTexImage alias_shape;
                int composed = restoring || historical ? 0 :
                    vk_texture_alias_sample_capture_locked(logical, &alias, &sample, &alias_shape, 0);''',
'''                VkTextureSample sample = {0};
                unsigned flags = resource->exact ? VK_TEXTURE_READ_FORCE_COMPAT : 0;
                VkTextureAliasRead *alias = NULL;
                VkTexImage alias_shape;
                VkTextureSampleStatus status = restoring ? VK_TEXTURE_SAMPLE_PREPARE :
                    graphics_select_sample_locked(logical, flags, &sample, &alias, &alias_shape);
                const int historical = sample.historical;
                if (status == VK_TEXTURE_SAMPLE_ABSENT) continue;'''),
    ('''                if (composed < 0) return ordered ? VK_EXEC_GRAPHICS_UNAVAILABLE : VK_EXEC_GRAPHICS_NEEDS_ORDERED;
                if (composed > 0) {''',
'''                if (status == VK_TEXTURE_SAMPLE_UNAVAILABLE)
                    return ordered ? VK_EXEC_GRAPHICS_UNAVAILABLE : VK_EXEC_GRAPHICS_NEEDS_ORDERED;
                if (alias) {'''),
    ('''.member = k, .handle = handle, .token = token_of(handle), .sample = sample,
                        .alias = alias, .image = alias_shape, .seen = 1});''',
'''.member = k, .handle = handle, .sample = sample,
                        .alias = alias, .image = alias_shape, .seen = 1});'''),
    ('''                VkTextureSampleStatus status = VK_TEXTURE_SAMPLE_FALLBACK;
                if (!restoring && !historical && !resource->exact) status = graphics_sample_query_locked(native, &sample);
                if (!draw->sample_restore''',
'''                if (!draw->sample_restore'''),
    ('''                        VK_TEXTURE_READ_REQUIRED | (resource->exact ? VK_TEXTURE_READ_FORCE_COMPAT : 0), &sample);''',
'''                        VK_TEXTURE_READ_REQUIRED | flags, &sample);'''),
    ('''                GraphicsSample selected = {.shader = shader, .resource = resource, .stage = stage, .member = k,
                    .handle = handle, .token = token_of(handle), .sample = sample, .image = *sample.image, .seen = 1};''',
'''                uint64_t token = sample.registration || sample.historical ? 0 : token_of(handle);
                GraphicsSample selected = {.shader = shader, .resource = resource, .stage = stage, .member = k,
                    .handle = handle, .token = token, .sample = sample, .image = *sample.image, .seen = 1};'''),
    ('''                    status = vk_texture_sample_prepare_locked(native, &sample);''',
'''                    status = vk_texture_sample_prepare_locked(sample.native_slot, &sample);''')]
}
digests={}
patch=[]
for name,edits in changes.items():
    source=Path(name).read_bytes()
    text=source.decode()
    change=text
    for anchor,substitute in edits:
        assert change.count(anchor)==1,(name,anchor)
        change=change.replace(anchor,substitute,1)
    path=stage/'edit'/name
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_bytes(change.encode())
    digests[name]=[sha256(source).hexdigest(),sha256(path.read_bytes()).hexdigest()]
    patch.extend(unified_diff(text.splitlines(keepends=True),change.splitlines(keepends=True),'a/'+name,'b/'+name))
(stage/'reviewed.patch').write_bytes(''.join(patch).encode())
digests['patch']=sha256((stage/'reviewed.patch').read_bytes()).hexdigest()
(stage/'hashes.json').write_text(json.dumps(digests,indent=2)+'\n')
print(json.dumps(digests,indent=2))
