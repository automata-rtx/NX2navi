from difflib import unified_diff
from hashlib import sha256
import json
from pathlib import Path

root=Path.cwd()
out=root/'build/private-required-image-failure-report'
changes,delta={},[]

def assign(text, before, after):
    assert text.count(before)==1,before
    return text.replace(before,after)

def slice_edit(text, start, stop, edit):
    pos=text.index(start)
    end=text.index(stop,pos+len(start))
    return text[:pos]+edit(text[pos:end])+text[end:]

def emit(name, edit):
    original=(root/name).read_bytes()
    assert b'\r\n' not in original
    before=original.decode()
    after=edit(before)
    assert before!=after
    dest=out/'edited'/name
    dest.parent.mkdir(parents=True,exist_ok=True)
    dest.write_bytes(after.encode())
    changes[name]=dict(original=sha256(original).hexdigest(),result=sha256(dest.read_bytes()).hexdigest(),file=str(dest))
    delta.extend(unified_diff(before.splitlines(True),after.splitlines(True),fromfile='a/'+name,tofile='b/'+name))

def texture_header(s):
    s=assign(s,'} VkTextureSampleStatus;\n','''} VkTextureSampleStatus;

typedef struct {
    const char *stage;
    RcRegistryPosition position;
    RcRegistryResult result;
    VkImage image;
    uint64_t registration, material, address, bytes, upload_retry;
    uint8_t recorded, uploaded;
} VkTextureSampleRefusal;
''')
    return assign(s,'''VkTextureSampleStatus vk_texture_resolve_sample_locked(int logical, unsigned flags, VkTextureSample *out);''',
'''VkTextureSampleStatus vk_texture_resolve_sample_locked(int logical, unsigned flags, VkTextureSample *out);
// On a definitive refusal, export facts from the same selector. No second provider lookup.
VkTextureSampleStatus vk_texture_resolve_sample_report_locked(int logical, unsigned flags, VkTextureSample *out,
                                                              VkTextureSampleRefusal *refused);''')

def exec_header(s):
    return assign(s,'''    RcRegistryNativeImageFailure coverage;
};''','''    RcRegistryNativeImageFailure coverage;
    VkTextureSampleRefusal sampled_source;
    struct {
        RcRegistryPosition position;
        uint32_t member;
        VkTextureSampleStatus status;
        uint8_t present;
    } sample;
    struct {
        RcRegistryPosition position;
        uint64_t address, bytes;
        uint32_t guest_format, native_format, width, height, samples, level, layer, layers;
        uint8_t present, seeded, native_checked, preserve;
    } load;
};''')

def texture(s):
    s=assign(s,'recording %llu/%llu; uploaded %u retry %u held image %#llx',
               'recording %llu/%llu; uploaded %u retry %llu held image %#llx')
    s=assign(s,'e->uploaded, e->up_retry, (unsigned long long)e->pub.image);',
               'e->uploaded, (unsigned long long)e->up_retry, (unsigned long long)e->pub.image);')
    s=assign(s,'''static VkTextureSampleStatus texture_sample_prepare_locked(int id, VkTextureSample *out, int budgeted) {''',
'''static const char *texture_source_refusal_name(unsigned stage) {
    static const char *const names[] = {"unrecorded", "mapping-acquisition", "operation-effects",
        "registry-authority", "host-write-tracking", "observation-race", "snapshot-capacity",
        "snapshot-mapping", "snapshot-changed", "snapshot-commit", "no-snapshot", "material-restore",
        "binding-permission", "upload-unavailable"};
    return stage < sizeof names / sizeof names[0] ? names[stage] : "unrecorded";
}

static void sample_refusal_record(VkTextureSampleRefusal *refused, const TexSlot *slot,
                                  const Tex *entry, const char *fallback) {
    if (!refused) return;
    const tex_t *descriptor = slot->registration ? &slot->registration->descriptor : &slot->t;
    *refused = (VkTextureSampleRefusal){.stage = fallback,
        .registration = slot->registration ? slot->registration->handle.id : 0,
        .address = (uintptr_t)descriptor->mem, .bytes = descriptor->L.size};
    if (!entry) return;
    refused->material = entry->t.serial;
    refused->image = entry->pub.image;
    refused->uploaded = !!entry->uploaded;
    refused->upload_retry = entry->up_retry;
    if (entry->source_refusal && rc_registry_position_valid(entry->source_refusal_position) &&
        !rc_registry_position_compare(entry->source_refusal_position,
                                                               vk_exec_resource_position())) {
        refused->stage = texture_source_refusal_name(entry->source_refusal);
        refused->position = entry->source_refusal_position;
        refused->result = entry->source_refusal_result;
        refused->recorded = 1;
    }
}

static VkTextureSampleStatus texture_sample_prepare_locked(int id, VkTextureSample *out, int budgeted,
                                                           VkTextureSampleRefusal *refused) {''')
    def prepare(s):
        s=assign(s,'''            resource_path.unavailable++;
            return VK_TEXTURE_SAMPLE_UNAVAILABLE;''','''            resource_path.unavailable++;
            sample_refusal_record(refused, s, NULL, "no-provider");
            return VK_TEXTURE_SAMPLE_UNAVAILABLE;''')
        s=assign(s,'''        source_note_refusal(e, SOURCE_REFUSAL_RESTORE, RC_REGISTRY_UNSUPPORTED);
        return''','''        source_note_refusal(e, SOURCE_REFUSAL_RESTORE, RC_REGISTRY_UNSUPPORTED);
        sample_refusal_record(refused, s, e, "material-restore");
        return''')
        s=assign(s,'''        source_note_refusal(e, SOURCE_REFUSAL_PERMISSION, RC_REGISTRY_BLOCKED);
        return''','''        source_note_refusal(e, SOURCE_REFUSAL_PERMISSION, RC_REGISTRY_BLOCKED);
        sample_refusal_record(refused, s, e, "binding-permission");
        return''')
        return assign(s,'''        source_note_refusal(e, SOURCE_REFUSAL_UPLOAD, RC_REGISTRY_UNSUPPORTED);
        return''','''        source_note_refusal(e, SOURCE_REFUSAL_UPLOAD, RC_REGISTRY_UNSUPPORTED);
        sample_refusal_record(refused, s, e, "upload-unavailable");
        return''')
    s=slice_edit(s,'static VkTextureSampleStatus texture_sample_prepare_locked(', 'VkTextureSampleStatus vk_texture_sample_prepare_locked(',prepare)
    s=assign(s,'return texture_sample_prepare_locked(id, out, 0);','return texture_sample_prepare_locked(id, out, 0, NULL);')
    s=assign(s,'''static const VkTexImage *texture_by_slot_locked(int id, view_t *view, int *has_view, VkTextureSampleStatus *status);''',
'''static const VkTexImage *texture_by_slot_locked(int id, view_t *view, int *has_view, VkTextureSampleStatus *status,
                                                 VkTextureSampleRefusal *refused);''')
    s=assign(s,'''VkTextureSampleStatus vk_texture_resolve_sample_locked(int logical, unsigned flags, VkTextureSample *out) {
    *out = (VkTextureSample){.native_slot = -1};''','''VkTextureSampleStatus vk_texture_resolve_sample_report_locked(int logical, unsigned flags, VkTextureSample *out,
                                                               VkTextureSampleRefusal *refused) {
    *out = (VkTextureSample){.native_slot = -1};
    if (refused) *refused = (VkTextureSampleRefusal){0};''')
    s=assign(s,'''            result = texture_sample_prepare_locked(native, out, !(flags & VK_TEXTURE_READ_REQUIRED));''',
'''            result = texture_sample_prepare_locked(native, out, !(flags & VK_TEXTURE_READ_REQUIRED), refused);''')
    s=assign(s,'''        out->image = texture_by_slot_locked(native, &out->view, &out->has_view, &result);''',
'''        out->image = texture_by_slot_locked(native, &out->view, &out->has_view, &result, refused);''')
    s=assign(s,'''    out->native_slot = native;
    return result;
}

int vk_texture_sample_wait_gpa_locked''','''    out->native_slot = native;
    return result;
}

VkTextureSampleStatus vk_texture_resolve_sample_locked(int logical, unsigned flags, VkTextureSample *out) {
    return vk_texture_resolve_sample_report_locked(logical, flags, out, NULL);
}

int vk_texture_sample_wait_gpa_locked''')
    s=assign(s,'''static const VkTexImage *texture_by_slot_locked(int id, view_t *view, int *has_view, VkTextureSampleStatus *status) {''',
'''static const VkTexImage *texture_by_slot_locked(int id, view_t *view, int *has_view, VkTextureSampleStatus *status,
                                                 VkTextureSampleRefusal *refused) {''')
    s=assign(s,'''    if (e && !preserve_pool_contents_current(e)) {
        if (status) *status = VK_TEXTURE_SAMPLE_UNAVAILABLE;''',
'''    if (e && !preserve_pool_contents_current(e)) {
        sample_refusal_record(refused, s, e, "preserved-source");
        if (status) *status = VK_TEXTURE_SAMPLE_UNAVAILABLE;''')
    s=assign(s,'''                            missing ? RC_REGISTRY_UNSUPPORTED : RC_REGISTRY_BLOCKED);
        if (status) *status = VK_TEXTURE_SAMPLE_CANONICAL_REFUSED;''',
'''                            missing ? RC_REGISTRY_UNSUPPORTED : RC_REGISTRY_BLOCKED);
        sample_refusal_record(refused, s, e, missing ? "upload-unavailable" : "binding-permission");
        if (status) *status = VK_TEXTURE_SAMPLE_CANONICAL_REFUSED;''')
    return assign(s,'''return texture_by_slot_locked(id, view, has_view, NULL);''','''return texture_by_slot_locked(id, view, has_view, NULL, NULL);''')

def draw(s):
    s=assign(s,'''                VkTextureSample sample = {0};
                unsigned flags = resource->exact ? VK_TEXTURE_READ_FORCE_COMPAT : 0;
                VkTextureAliasRead *alias = NULL;''','''                VkTextureSample sample = {0};
                VkTextureSampleRefusal refused = {0};
                unsigned flags = resource->exact ? VK_TEXTURE_READ_FORCE_COMPAT : 0;
                VkTextureAliasRead *alias = NULL;''')
    s=assign(s,'''                    status = vk_texture_resolve_sample_locked(logical,
                        VK_TEXTURE_READ_REQUIRED | flags, &sample);''','''                    status = vk_texture_resolve_sample_report_locked(logical,
                        VK_TEXTURE_READ_REQUIRED | flags, &sample, &refused);''')
    return assign(s,'''                    return graphics_sample_failure(draw, ordered ? VK_EXEC_GRAPHICS_UNAVAILABLE : VK_EXEC_GRAPHICS_NEEDS_ORDERED,
                        status == VK_TEXTURE_SAMPLE_GONE ? VK_EXEC_PREPARATION_MAPPING :
                        status == VK_TEXTURE_SAMPLE_UNAVAILABLE ? VK_EXEC_PREPARATION_PLACEMENT : VK_EXEC_PREPARATION_ORDER,
                        status, nvn_stage, logical, (RcInterval){0});''','''                    const VkExecGraphicsResult result = ordered ? VK_EXEC_GRAPHICS_UNAVAILABLE :
                        VK_EXEC_GRAPHICS_NEEDS_ORDERED;
                    if (!refused.registration) refused.registration = sample.registration;
                    vk_exec_graphics_failure_set(draw, &(VkExecPreparationFailure){.owner = VK_EXEC_PREPARATION_IMAGE,
                        .reason = status == VK_TEXTURE_SAMPLE_GONE ? VK_EXEC_PREPARATION_MAPPING :
                            status == VK_TEXTURE_SAMPLE_UNAVAILABLE ? VK_EXEC_PREPARATION_PLACEMENT : VK_EXEC_PREPARATION_ORDER,
                        .result = result, .detail = status, .role = nvn_stage, .slot = logical,
                        .sampled_source = refused, .sample = {.position = draw->read_position, .member = k,
                            .status = status, .present = 1}});
                    return result;''')

def execution(s):
    s=assign(s,'''                failure->stage = "attachment-load-capture";''',
'''                failure->stage = "attachment-load-capture";
                failure->load.position = vk_exec_resource_position();
                failure->load.present = 1;
                failure->load.seeded = seeds[i] != NULL;
                if (target) {
                    failure->load.address = (uintptr_t)target->mem;
                    failure->load.bytes = target->L.size;
                    failure->load.guest_format = target->d.format;
                    failure->load.width = target->d.width;
                    failure->load.height = target->d.height;
                    failure->load.samples = target->d.samples;
                }''')
    s=assign(s,'''            .stage = seed ? "load-seed-current" : "load-native-current",
        };''','''            .stage = seed ? "load-seed-current" : "load-native-current",
            .load = {.position = vk_exec_resource_position(), .present = 1, .seeded = seed != NULL,
                .native_checked = 1, .preserve = image->preserve_pool_bytes,
                .address = target->tex ? (uintptr_t)target->tex->mem : image->addr,
                .bytes = target->tex ? target->tex->L.size : 0,
                .guest_format = target->tex ? target->tex->d.format : 0, .native_format = target->format,
                .width = target->width, .height = target->height, .samples = target->samples,
                .level = target->level, .layer = target->base_layer, .layers = target->layers},
        };''')
    return assign(s,'''        reason = details;
        if (failure->registration || failure->image || failure->coverage.gate) {''',
'''        reason = details;
        if (failure->sample.present) {
            const VkTextureSampleRefusal *source = &failure->sampled_source;
            rt_log("vk: required graphics sampled source read=%llu/%llu stage=%u member=%u logical=%u status=%d "
                "selection=%s recorded=%u cause-read=%llu/%llu registry=%d registration=%llu material=%llu "
                "image=%p address=0x%llx bytes=0x%llx uploaded=%d upload-retry=%llu",
                (unsigned long long)failure->sample.position.scene, (unsigned long long)failure->sample.position.ordinal,
                failure->role, failure->sample.member, failure->slot, failure->sample.status,
                source->stage ? source->stage : "unrecorded", source->recorded,
                (unsigned long long)source->position.scene, (unsigned long long)source->position.ordinal,
                source->recorded ? (int)source->result : -1, (unsigned long long)source->registration,
                (unsigned long long)source->material, (void *)source->image,
                (unsigned long long)source->address, (unsigned long long)source->bytes,
                source->material ? source->uploaded : -1, (unsigned long long)source->upload_retry);
        }
        if (failure->load.present) {
            rt_log("vk: required graphics attachment load read=%llu/%llu stage=%s slot=%u seed=%u "
                "native-checked=%u preserve=%d address=0x%llx bytes=0x%llx guest-format=%u native-format=%u "
                "extent=%ux%u samples=%u mip=%u layer=%u/%u",
                (unsigned long long)failure->load.position.scene, (unsigned long long)failure->load.position.ordinal,
                failure->stage ? failure->stage : "prepare", failure->slot, failure->load.seeded,
                failure->load.native_checked, failure->load.native_checked ? failure->load.preserve : -1,
                (unsigned long long)failure->load.address, (unsigned long long)failure->load.bytes,
                failure->load.guest_format, failure->load.native_format, failure->load.width, failure->load.height,
                failure->load.samples, failure->load.level, failure->load.layer, failure->load.layers);
        }
        if (failure->registration || failure->image || failure->coverage.gate) {''')

for name, edit in [('runtime/texture_resource.h',texture_header),('runtime/vk_exec.h',exec_header),
                   ('runtime/vk_texture.c',texture),('runtime/vk_exec_draw.c',draw),('runtime/vk_exec.c',execution)]:
    emit(name,edit)
patch=out/'required-image-failure-report.patch'
patch.write_bytes(''.join(delta).encode())
(out/'manifest.json').write_text(json.dumps(dict(patch_sha256=sha256(patch.read_bytes()).hexdigest(),files=changes),indent=2)+'\n')
print(sha256(patch.read_bytes()).hexdigest())
