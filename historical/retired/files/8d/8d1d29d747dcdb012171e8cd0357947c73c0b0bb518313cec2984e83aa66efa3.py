from difflib import unified_diff
from pathlib import Path

root = Path.cwd()
private = root / "build/private-historical-texture-owner"
patch = []

def edit(name, work):
    original = (root/name).read_bytes().decode("utf-8")
    result = work(original.replace("\r\n","\n"))
    if "\r\n" in original:
        assert original.count("\r\n") == original.count("\n"), name
        result = result.replace("\n","\r\n")
    assert original != result, name
    out=private/name
    out.parent.mkdir(parents=True,exist_ok=True)
    out.write_bytes(result.encode("utf-8"))
    patch.extend(unified_diff(original.splitlines(True),result.splitlines(True),fromfile="a/"+name,tofile="b/"+name))

def swap(text,old,new):
    assert text.count(old)==1,old
    return text.replace(old,new)

def uses(text):
    text = swap(text, """static void texture_use_active_remove(TextureUseBatch *batch) {""",
"""static void texture_use_scene_material_locked(TextureMaterialInstance *instance, const TextureMaterialUse *owner) {
    TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
    if (batch) texture_use_insert(&batch->head, batch->buckets, instance, owner);
}

static void texture_use_active_remove(TextureUseBatch *batch) {""")
    return swap(text, """// Query the selected native set's descriptor owner. The texture lock protects the borrowed instance.
static const TextureMaterialInstance *texture_publication_image_locked(const TextureImagePublication *set,
                                                                         uint32_t descriptor, VkImage expected) {
    if (!set || !expected || descriptor >= set->entry_limit || !set->entry_capacity) return NULL;
    uint32_t slot = texture_publication_entry_at(set, descriptor);
    const TextureUseNode *owner = set->entries[slot].use;
    if (!owner || !owner->publication_refs || !owner->use.instance || owner->use.instance->value.image != expected)
        return NULL;
    return owner->use.instance;
}""",
"""// The texture lock protects the indexed owner until the caller forks its use.
static const TextureUseNode *texture_publication_owner_locked(const TextureImagePublication *set,
                                                               uint32_t descriptor, VkImage expected) {
    if (!set || !expected || descriptor >= set->entry_limit || !set->entry_capacity) return NULL;
    uint32_t slot = texture_publication_entry_at(set, descriptor);
    const TextureUseNode *owner = set->entries[slot].use;
    if (!owner || !owner->publication_refs || !owner->use.instance || owner->use.instance->value.image != expected)
        return NULL;
    return owner;
}

static const TextureMaterialInstance *texture_publication_image_locked(const TextureImagePublication *set,
                                                                         uint32_t descriptor, VkImage expected) {
    const TextureUseNode *owner = texture_publication_owner_locked(set, descriptor, expected);
    return owner ? owner->use.instance : NULL;
}""")

def registration(text):
    text = swap(text, "    uint64_t selected_instance;\n    int native_slot;", "    uint64_t selected_instance, exact_instance;\n    int native_slot;")
    text = swap(text, """static const VkTexImage *texture_registration_selected(const TexSlot *slot, int id, view_t *view,
                                                       uint8_t *has_view) {""",
"""static const VkTexImage *texture_registration_selected(const TexSlot *slot, int id, view_t *view,
                                                       uint8_t *has_view, uint64_t *instance_id) {""")
    text = swap(text, """            *has_view = record->has_selected_view;
            return &record->selected;""",
"""            *has_view = record->has_selected_view;
            *instance_id = instance->value.id;
            return &record->selected;""")
    text = swap(text, """    if (entry) {
        if (entry->t.serial == record->descriptor.serial && entry->material && entry->material_version.id &&
            entry->uploaded && !entry->up_retry && entry->pub.image && !entry->pub.gpu_owned && !entry->pub.skip &&
            entry->pub.type == VK_IMAGE_TYPE_2D && content_use_image_find(entry->pub.image)) {""",
"""    if (entry) {
        const TextureMaterialInstance *instance = content_use_image_find(entry->pub.image);
        if (entry->t.serial == record->descriptor.serial && entry->material && entry->material_version.id &&
            entry->uploaded && !entry->up_retry && entry->pub.image && !entry->pub.gpu_owned && !entry->pub.skip &&
            !entry->pub.gone && entry->pub.type == VK_IMAGE_TYPE_2D && instance &&
            entry->material->resident.instance == instance) {""")
    text = swap(text, """                *has_view = slot->chas_view;
            }
            return &entry->pub;""",
"""                *has_view = slot->chas_view;
            }
            *instance_id = instance->value.id;
            return &entry->pub;""")
    text = swap(text, """    uint8_t has_view;
    const VkTexImage *image = texture_registration_selected(slot, id, &view, &has_view);""",
"""    uint8_t has_view;
    uint64_t instance;
    const VkTexImage *image = texture_registration_selected(slot, id, &view, &has_view, &instance);""")
    text = swap(text, """    record->exact = *image;
    record->exact_view = view;""",
"""    record->exact = *image;
    record->exact_instance = instance;
    record->exact_view = view;""")
    text = swap(text, "if (!image || !image->image || image->gpu_owned || image->skip || image->type != VK_IMAGE_TYPE_2D) return;",
        "if (!image || !image->image || image->gone || image->gpu_owned || image->skip || image->type != VK_IMAGE_TYPE_2D) return;")
    text = swap(text, """    if (!instance || !entry || &entry->pub != image || entry->t.serial != record->descriptor.serial ||
        !entry->material_version.id || !entry->uploaded || entry->up_retry) return;""",
"""    if (!instance || !entry || &entry->pub != image || entry->t.serial != record->descriptor.serial ||
        !entry->material || entry->material->resident.instance != instance ||
        !entry->material_version.id || !entry->uploaded || entry->up_retry) return;""")
    text = swap(text, """static int texture_registration_resolve(int logical, const TextureRegistration **record, int *native) {
    *record = NULL;""",
"""static int texture_registration_resolve_owner(int logical, const TextureRegistration **record, int *native,
                                              const TextureUseNode **retained) {
    *record = NULL;
    if (retained) *retained = NULL;""")
    text = swap(text, """    *record = p;
    return texture_registration_ordinary(&p->descriptor) && p->exact.image ?
        VK_TEXTURE_REGISTRATION_EXACT : VK_TEXTURE_REGISTRATION_GONE;
}""",
"""    *record = p;
    if (!texture_registration_ordinary(&p->descriptor) || !p->exact_instance || p->exact.gone)
        return VK_TEXTURE_REGISTRATION_GONE;
    const TextureUseNode *material = texture_publication_owner_locked(texture_registration_images, p->handle.index,
                                                                   p->exact.image);
    if (!material || material->use.instance->value.id != p->exact_instance)
        return VK_TEXTURE_REGISTRATION_GONE;
    if (retained) *retained = material;
    return VK_TEXTURE_REGISTRATION_EXACT;
}

static int texture_registration_resolve(int logical, const TextureRegistration **record, int *native) {
    return texture_registration_resolve_owner(logical, record, native, NULL);
}""")
    return swap(text, """    const TextureRegistration *record;
    int status = texture_registration_resolve(id, &record, native);
    if (status <= 0) return status;
    vk_texture_use_images(&record->exact.image, 1);""",
"""    const TextureRegistration *record;
    const TextureUseNode *owner;
    int status = texture_registration_resolve_owner(id, &record, native, &owner);
    if (status <= 0) return status;
    texture_use_scene_material_locked(owner->use.instance, &owner->use);""")

def texture(text):
    text = swap(text, """    if (copy->material) {
        const VkImage images[] = {img->image, copy->image.image};
        vk_texture_use_images(images, 2); // The actual GPU copy owns both physical instances.
    }
    VkTexImage *f = &copy->image;""",
"""    VkTexImage *f = &copy->image;""")
    text = swap(text, """    flat3d_record(img, copy, &ci, layer, ordered_cb, position);""",
"""    if (copy->material) {
        const VkImage images[] = {img->image, copy->image.image};
        vk_texture_use_images(images, 2); // The actual GPU copy owns both physical instances.
    }
    flat3d_record(img, copy, &ci, layer, ordered_cb, position);""")
    text = swap(text, """static int present_source_retain(VkTexturePresentSource *source, const VkTexImage *image, const Tex *entry) {""",
"""static int texture_history_sample_locked(int logical, VkTextureSample *out, int *native, int recording) {
    const TextureRegistration *record;
    const TextureUseNode *owner;
    int status = texture_registration_resolve_owner(logical, &record, native, &owner);
    if (status == VK_TEXTURE_REGISTRATION_EXACT) {
        *out = (VkTextureSample){.image = &record->exact, .view = record->exact_view, .has_view = record->has_exact_view,
            .native_slot = -1, .historical = status, .registration = record->handle.id};
        if (recording) texture_use_scene_material_locked(owner->use.instance, &owner->use);
    }
    return status;
}

int vk_texture_history_sample_current_locked(int logical, uint64_t registration, VkImage image) {
    const TextureRegistration *record;
    return texture_registration_resolve(logical, &record, NULL) == VK_TEXTURE_REGISTRATION_EXACT &&
        record->handle.id == registration && record->exact.image == image;
}

static VkTexturePresentSource *texture_history_sample_retain(const TextureUseNode *owner) {
    VkTexturePresentSource *hold = calloc(1, sizeof *hold);
    if (!hold) return NULL;
    if (texture_use_retain_instance(&hold->material, owner->use.instance, &owner->use) == RC_LIFETIME_OK) return hold;
    free(hold);
    return NULL;
}

VkTexturePresentSource *vk_texture_history_sample_retain_locked(int logical, uint64_t registration, VkImage image) {
    const TextureRegistration *record;
    const TextureUseNode *owner;
    if (texture_registration_resolve_owner(logical, &record, NULL, &owner) != VK_TEXTURE_REGISTRATION_EXACT ||
        record->handle.id != registration || record->exact.image != image) return NULL;
    return texture_history_sample_retain(owner);
}

static int present_source_retain(VkTexturePresentSource *source, const VkTexImage *image, const Tex *entry) {""")
    text = swap(text, """    const TextureRegistration *history;
    int native;
    int historical = texture_registration_resolve(logical, &history, &native);
    VkTextureSampleStatus status = VK_TEXTURE_SAMPLE_FALLBACK;
    *out = (VkTextureSample){.native_slot = native, .historical = historical};
    if (historical == VK_TEXTURE_REGISTRATION_GONE)""",
"""    int native;
    int historical = texture_history_sample_locked(logical, out, &native, 0);
    if (historical == VK_TEXTURE_REGISTRATION_EXACT) return VK_TEXTURE_SAMPLE_READY;
    VkTextureSampleStatus status = VK_TEXTURE_SAMPLE_FALLBACK;
    *out = (VkTextureSample){.native_slot = native, .historical = historical};
    if (historical == VK_TEXTURE_REGISTRATION_GONE)""")
    text = swap(text, """    if (image) *image = NULL;
    const TextureRegistration *record;
    int history = texture_registration_resolve(logical, &record, NULL);
    if (history == VK_TEXTURE_REGISTRATION_CURRENT) return VK_TEXTURE_SAMPLE_FALLBACK;""",
"""    if (image) *image = NULL;
    const TextureRegistration *record;
    const TextureUseNode *owner;
    int history = texture_registration_resolve_owner(logical, &record, NULL, &owner);
    if (history == VK_TEXTURE_REGISTRATION_CURRENT) return VK_TEXTURE_SAMPLE_FALLBACK;""")
    text = swap(text, """    TextureMaterialInstance *source = content_use_image_find(record->exact.image);
    if (!source || source != texture_publication_image_locked(texture_registration_images, record->handle.index,
                                                                record->exact.image)) return VK_TEXTURE_SAMPLE_GONE;
    RcRegistryPosition read = vk_exec_resource_position();""",
"""    TextureMaterialInstance *source = owner->use.instance;
    RcRegistryPosition read = vk_exec_resource_position();""")
    text = swap(text, "if (texture_use_retain_instance(&input->source_use, source, NULL) != RC_LIFETIME_OK)",
                "if (texture_use_retain_instance(&input->source_use, source, &owner->use) != RC_LIFETIME_OK)")
    text = swap(text, """    const TextureRegistration *record;
    if (plan->scope != vk_exec_texture_registration_scope() ||
        rc_registry_position_compare(plan->read, vk_exec_resource_position()) ||
        texture_registration_resolve(plan->logical, &record, NULL) != VK_TEXTURE_REGISTRATION_EXACT ||
        record->handle.id != plan->registration.id || record->handle.index != plan->registration.index ||
        record->exact.image != plan->source.image ||
        texture_publication_image_locked(texture_registration_images, record->handle.index, plan->source.image) !=
            plan->source_use.use.instance) return NULL;""",
"""    const TextureRegistration *record;
    const TextureUseNode *owner;
    if (plan->scope != vk_exec_texture_registration_scope() ||
        rc_registry_position_compare(plan->read, vk_exec_resource_position()) ||
        texture_registration_resolve_owner(plan->logical, &record, NULL, &owner) != VK_TEXTURE_REGISTRATION_EXACT ||
        record->handle.id != plan->registration.id || record->handle.index != plan->registration.index ||
        record->exact.image != plan->source.image || owner->use.instance != plan->source_use.use.instance) return NULL;""")
    text = swap(text, """    flat3d_record(&plan->source, copy, &plan->recipe, plan->layer, cb, plan->read);""",
"""    texture_use_scene_material_locked(source, &plan->source_use.use);
    texture_use_scene_material_locked(copy->material->resident.instance, NULL);
    flat3d_record(&plan->source, copy, &plan->recipe, plan->layer, cb, plan->read);""")
    text = swap(text, """    int historical = texture_registration_image(logical, &out->image, &out->view, &out->has_view, NULL, &native);""",
        "    int historical = texture_history_sample_locked(logical, out, &native, 1);")
    text = swap(text, """    const TextureRegistration *history;
    int native;
    int status = texture_registration_resolve(logical, &history, &native);
    const VkTexImage *image = NULL;
    if (status == VK_TEXTURE_REGISTRATION_EXACT) {
        // The historical native image has its own immutable provider. A live writer at the same guest address does not
        // change this read into a view of that writer's private allocation.
        image = &history->exact;
        *view = history->exact_view;
        *has_view = history->has_exact_view;
    } else if (status == VK_TEXTURE_REGISTRATION_CURRENT && native >= 0) {""",
"""    const TextureRegistration *history;
    const TextureUseNode *owner;
    int native;
    int status = texture_registration_resolve_owner(logical, &history, &native, &owner);
    const VkTexImage *image = NULL;
    if (status == VK_TEXTURE_REGISTRATION_EXACT) {
        *hold = texture_history_sample_retain(owner);
        if (*hold) {
            *out = history->exact;
            *view = history->exact_view;
            *has_view = history->has_exact_view;
        }
        unlock();
        return *hold != NULL;
    }
    if (status == VK_TEXTURE_REGISTRATION_CURRENT && native >= 0) {""")
    return text

def header(text):
    return swap(text, """} VkTextureSample;

// Attribute activity""",
"""} VkTextureSample;

// A historical READY sample carries its finalized registration and an immutable provider. No current native slot.
int vk_texture_history_sample_current_locked(int logical, uint64_t registration, VkImage image);
VkTexturePresentSource *vk_texture_history_sample_retain_locked(int logical, uint64_t registration, VkImage image);

// Attribute activity""")

def draw(text):
    text = swap(text, """    if (!sample->image.image && sample->sample.registration && !sample->alias)
""",
"""    if (sample->sample.historical == VK_TEXTURE_REGISTRATION_EXACT)
        return vk_texture_history_sample_current_locked(NVN_HANDLE_TEX(sample->handle), sample->sample.registration,
                                                         sample->image.image);
    if (!sample->image.image && sample->sample.registration && !sample->alias)
""")
    text = swap(text, """    if (!sample->sample.historical)
        return sample->token && token_of(sample->handle) == sample->token &&
            vk_texture_binding_receipt_locked(sample->sample.native_slot, sample->image.image, NULL);
    VkImage exact = VK_NULL_HANDLE;
    return vk_texture_registration_expected_locked(NVN_HANDLE_TEX(sample->handle), &exact) ==
        VK_TEXTURE_REGISTRATION_EXACT && exact == sample->image.image;""",
"""    return !sample->sample.historical && sample->token && token_of(sample->handle) == sample->token &&
        vk_texture_binding_receipt_locked(sample->sample.native_slot, sample->image.image, NULL);""")
    text = swap(text, """                selected.hold = sample.historical ? NULL :
                    vk_texture_present_retain_image(sample.image, sample.image->image);
                if (!selected.hold && !sample.historical) {
                    if (!shape && !sample.canonical && !sample.projected && !restoring) continue;
                    VkExecGraphicsResult refused = ordered
                        ? (sample.canonical || sample.projected || restoring ?""",
"""                selected.hold = sample.historical == VK_TEXTURE_REGISTRATION_EXACT
                    ? vk_texture_history_sample_retain_locked(logical, sample.registration, sample.image->image)
                    : vk_texture_present_retain_image(sample.image, sample.image->image);
                if (!selected.hold) {
                    if (!shape && !sample.canonical && !sample.projected && !sample.historical && !restoring) continue;
                    VkExecGraphicsResult refused = ordered
                        ? (sample.canonical || sample.projected || sample.historical || restoring ?""")
    return swap(text, """                if (!picked.sample.historical) {
                    picked.hold = vk_texture_present_retain_image(image, image->image);
                    if (!picked.hold) {
                        if (!picked.sample.canonical && !picked.sample.projected) continue;
                        result = VK_EXEC_GRAPHICS_UNAVAILABLE;
                        break;
                    }
                }""",
"""                picked.hold = picked.sample.historical == VK_TEXTURE_REGISTRATION_EXACT
                    ? vk_texture_history_sample_retain_locked(logical, picked.sample.registration, image->image)
                    : vk_texture_present_retain_image(image, image->image);
                if (!picked.hold) {
                    if (!picked.sample.canonical && !picked.sample.projected && !picked.sample.historical) continue;
                    result = VK_EXEC_GRAPHICS_UNAVAILABLE;
                    break;
                }""")

for name,change in (
    ("runtime/vk_texture_uses.h",uses),("runtime/vk_texture_registrations.h",registration),
    ("runtime/vk_texture.c",texture),("runtime/texture_resource.h",header),("runtime/vk_exec_draw.c",draw),
):
    edit(name, change)
(private/"runtime.patch").write_bytes("".join(patch).encode("utf-8"))
