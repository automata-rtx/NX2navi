// The smallest BC4 read can independently verify its single physical block within one ordered scope.
enum { CPU_SAMPLE_BLOCK_BYTES = 8, CPU_SAMPLE_BLOCK_STORAGE = 4096 };
typedef enum {
    CPU_SAMPLE_RAW_IMPORT, CPU_SAMPLE_INELIGIBLE_REGISTRATION, CPU_SAMPLE_ADDRESS_ALIAS, CPU_SAMPLE_GUEST_REGION,
    CPU_SAMPLE_REMAP, CPU_SAMPLE_PROTECTION, CPU_SAMPLE_POOL_MISSING, CPU_SAMPLE_SHADOW,
    CPU_SAMPLE_POOL_NOT_RAW, CPU_SAMPLE_SAME_OPERATION_WRITER, CPU_SAMPLE_REGISTRY_LEASE,
    CPU_SAMPLE_EARLIER_PRODUCER, CPU_SAMPLE_SOURCE_UNCERTAIN, CPU_SAMPLE_UNTRACKED, CPU_SAMPLE_CAPTURE_REFUSED,
    CPU_SAMPLE_READ_STALE, CPU_SAMPLE_UNAVAILABLE, CPU_SAMPLE_CONVERTED_RECIPE, CPU_SAMPLE_REASON_COUNT
} CpuSampleReason;

static void cpu_sample_reason(const VkCpuSampleRead *read, CpuSampleReason reason, RcRegistryResult registry) {
    static uint8_t counts[7][CPU_SAMPLE_REASON_COUNT]; // Texture lock held.
    unsigned sample_class = read->volume ? 6 : read->segmented ? 5 : read->astc_policy ? 3 + (read->layers > 1) : read->layers > 1 ? 2 : read->levels > 1;
    uint8_t *reports = counts[sample_class];
    static const char *const reasons[] = {
        "raw-import", "registration", "address-alias", "guest-region", "remap", "protection", "pool-missing",
        "shadow-import", "pool-not-raw", "same-operation-writer", "registry-lease", "earlier-producer",
        "source-uncertain", "untracked", "capture-refused", "read-stale", "native-unavailable", "converted-recipe"
    };
    if (reports[reason] >= 4) return;
    reports[reason]++;
    rt_log("resource-core cpu-sample qualification frame=%llu scene=%llu ordinal=%llu slot=%d serial=%llu "
           "address=%#llx storage=%llu mapping=%llu backing=%#llx coverage=%d result=%s nvn_format=%u mips=%u layers=%u",
           (unsigned long long)frames_now(), (unsigned long long)read->position.scene,
           (unsigned long long)read->position.ordinal, read->slot, (unsigned long long)read->serial,
           (unsigned long long)read->address, (unsigned long long)read->size, (unsigned long long)read->mapping,
           (unsigned long long)(uintptr_t)read->backing_buffer, (int)registry, reasons[reason], read->nvn_format,
           read->levels, read->layers);
}

static int cpu_sample_shape(const tex_t *t, const view_t *view, uint8_t *astc_policy) {
    *astc_policy = 0;
    const nvn_texdesc *d = &t->d;
    uint64_t address = (uintptr_t)t->mem;
    uint32_t levels = umax(d->levels, 1);
    uint32_t layers = t->L.layers;
    int array = d->target == NVN_TEXTURE_TARGET_2D_ARRAY;
    int volume = d->target == NVN_TEXTURE_TARGET_3D;
    if (!t->serial || !tex_mirrored(t) ||
        !(t->pool_flags & (NVN_MEMORY_POOL_FLAGS_CPU_CACHED | NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED)) ||
        (t->pool_flags & (NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) ||
        (!array && !volume && d->target != NVN_TEXTURE_TARGET_2D) || !d->width || !d->height || d->samples > 1 ||
        (array ? layers < 2 || d->depth != layers : layers != 1 || (volume ? !d->depth : d->depth > 1)) ||
        !t->L.bpb || t->L.size < t->L.bpb ||
        !t->L.layer_size || t->L.layer_size > t->L.size / layers || t->L.layer_size * layers != t->L.size ||
        levels > MATERIAL_LEVELS ||
        ((levels > 1 || layers > 1 || volume) && nvn_tex_is_linear(d)) ||
        address >= RT_ADDRESS_LIMIT || t->L.size > RT_ADDRESS_LIMIT - address) return 0;
    TexVkFormat native;
    if (!tex_vk_format(d->format, &native) || native.depth || native.stencil || native.expand_rgb) return 0;
    int astc = d->format >= NVN_FORMAT_RGBA_ASTC_4x4 && d->format <= NVN_FORMAT_RGBA_ASTC_12x12_SRGB;
    if (astc) {
        if (volume || native.vk == native.ideal) return 0;
        *astc_policy = material_astc_policy(&native);
        if (!material_astc_format_valid(&native, *astc_policy)) return 0;
    } else if (native.vk != native.ideal || native.astc_bw) return 0;
    TextureLayerPlan stripes;
    if ((t->L.size > MATERIAL_SNAPSHOT_LIMIT || layers > TEXTURE_SOURCE_MAX_SPANS / levels) &&
        (!*astc_policy || !texture_layer_plan(t, &stripes))) return 0;
    return !view || ((!view->set_format || view->format == d->format) &&
        (!view->set_target || view->target == d->target ||
         (*astc_policy && array && view->target == NVN_TEXTURE_TARGET_2D)) &&
        (!view->set_levels || view->base_level < levels) && (!view->set_layers || view->min_layer < layers));
}

static int cpu_sample_exact_block(const tex_t *t) {
    return t->d.target == NVN_TEXTURE_TARGET_2D && t->L.layers == 1 && t->d.format == NVN_FORMAT_RGTC1_UNORM &&
        t->d.width == 1 && t->d.height == 1 &&
        t->d.levels <= 1 && t->L.bpb == CPU_SAMPLE_BLOCK_BYTES && t->L.size <= CPU_SAMPLE_BLOCK_STORAGE &&
        (uintptr_t)t->mem % CPU_SAMPLE_BLOCK_BYTES == 0;
}

int vk_cpu_sample_candidate_locked(int id) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return 0;
    const TexSlot *slot = &tslots[id];
    if (!slot->finalized && slot->cpu_sample_mapping)
        return !slot->cpu_sample_astc_policy || !vk_hdr_track;
    TextureLayerPlan stripes;
    int large_array = slot->t.d.format >= NVN_FORMAT_RGBA_ASTC_4x4 &&
        slot->t.d.format <= NVN_FORMAT_RGBA_ASTC_12x12_SRGB && texture_layer_plan(&slot->t, &stripes);
    if (large_array) {
        VkCpuSampleRead probe = {.position = vk_exec_resource_position(), .address = (uintptr_t)slot->t.mem,
            .size = slot->t.L.size, .serial = slot->t.serial, .mapping = slot->cpu_sample_mapping, .slot = id,
            .nvn_format = slot->t.d.format, .levels = slot->t.d.levels, .layers = slot->t.L.layers, .segmented = 1};
        cpu_sample_reason(&probe, CPU_SAMPLE_INELIGIBLE_REGISTRATION, RC_REGISTRY_INVALID);
    }
    if (slot->t.d.format == NVN_FORMAT_RGTC1_UNORM && slot->t.d.width == 1 && slot->t.d.height == 1) {
        VkCpuSampleRead probe = {.position = vk_exec_resource_position(), .address = (uintptr_t)slot->t.mem,
            .size = slot->t.L.size, .serial = slot->t.serial, .mapping = slot->cpu_sample_mapping, .slot = id};
        cpu_sample_reason(&probe, CPU_SAMPLE_INELIGIBLE_REGISTRATION, RC_REGISTRY_INVALID);
    }
    return 0;
}

// Registration sets cpu_sample_mapping and republishes the slot generation. Keep diagnostic formats
// on the original path, which also records why candidate registrations were declined.
int vk_cpu_sample_registration_ineligible_locked(int id) {
    if (id < 0 || id >= ntslots || !tslots[id].used) return 1;
    const TexSlot *slot = &tslots[id];
    const nvn_texdesc *d = &slot->t.d;
    return !slot->cpu_sample_mapping &&
        !(d->format >= NVN_FORMAT_RGBA_ASTC_4x4 && d->format <= NVN_FORMAT_RGBA_ASTC_12x12_SRGB) &&
        !(d->format == NVN_FORMAT_RGTC1_UNORM && d->width == 1 && d->height == 1);
}

static int cpu_sample_attachment_disjoint(RcSourceRange source, VkImage sampled, const VkExecTarget *target) {
    if (!target->image) return 1;
    if (target->image == sampled || !target->tex || !target->img || target->img->gone) return 0;
    RcSourceRange attachment = {1, (uintptr_t)target->tex->mem, target->tex->L.size};
    // A target can name an alternate representation. When its original backing and represented address disagree,
    // leave both its current feedback decision and any sampled aliases with the working path.
    return attachment.offset == target->img->addr && rc_range_valid(attachment) && !rc_range_overlap(source, attachment);
}

static int cpu_sample_feedback_current_locked(const TexSlot *slot, int id, RcSourceRange source,
                                              const VkExec *ex, const Tex *entry, const Tex *alias) {
    if ((alias && (alias != entry || alias->next_at)) || (entry &&
        (entry->pub.gpu_owned || entry->material_writable || entry->superseded || entry->overwritten))) return 0;
    // Even a still-valid cached resolution may be an alias. The direct class only owns its original entry.
    if (slot->ce && slot->cgen == agen[sinfo[id] & 0xffff] && slot->ce != entry) return 0;
    VkImage sampled = entry ? entry->pub.image : VK_NULL_HANDLE;
    for (uint32_t i = 0; i < ex->pass_ncolor; i++)
        if (!cpu_sample_attachment_disjoint(source, sampled, &ex->color[i])) return 0;
    return cpu_sample_attachment_disjoint(source, sampled, &ex->depth);
}

static VkCpuSampleSelection cpu_sample_source_selection_locked(const TexSlot *slot, int id, uint16_t type) {
    TexKey key;
    make_key(&slot->t, &key);
    return (VkCpuSampleSelection){.entry = nvn_hm_get(&by_key, &key), .alias = nvn_hm_get(&by_addr, &key.addr),
        .membership = ndirty, .slot = id, .type = type};
}

static int cpu_sample_feedback_slot_locked(const TexSlot *slot, int id, uint16_t type, const VkExec *ex,
                                           VkCpuSampleSelection *selection) {
    if (!vk_cpu_sample_direct_type(type)) return 0;
    int array = slot->t.d.target == NVN_TEXTURE_TARGET_2D_ARRAY;
    int volume = slot->t.d.target == NVN_TEXTURE_TARGET_3D;
    if ((type == 4) != volume) return 0;
    int array_view = (type & 0x100) != 0;
    if (array != array_view && !(slot->cpu_sample_astc_policy && array)) return 0;
    if (array_view && slot->has_view && slot->v.set_target &&
        slot->v.target != NVN_TEXTURE_TARGET_2D_ARRAY) return 0;
    RcSourceRange source = {1, (uintptr_t)slot->t.mem, slot->t.L.size};
    if (!mem_mapping_range_unchanged(source.offset, source.size, slot->cpu_sample_mapping)) return 0;
    VkCpuSampleSelection selected = cpu_sample_source_selection_locked(slot, id, type);
    if (!cpu_sample_feedback_current_locked(slot, id, source, ex, selected.entry, selected.alias)) return 0;
    if (selection) *selection = selected;
    return 1;
}

int vk_cpu_sample_feedback_select_locked(int id, uint16_t type, const VkExec *ex,
                                         VkCpuSampleSelection *selection) {
    return vk_cpu_sample_candidate_locked(id) &&
        cpu_sample_feedback_slot_locked(&tslots[id], id, type, ex, selection);
}

// The texture dirty history is monotonic, including insertion/removal in both maps and slot registration.
// Writable and selected-image state can change without a membership change and are revalidated here.
int vk_cpu_sample_feedback_reuse_locked(int id, uint16_t type, const VkExec *ex,
                                        const VkCpuSampleSelection *selection) {
    if (selection->slot != id || selection->type != type || selection->membership != ndirty ||
        !vk_cpu_sample_candidate_locked(id)) return 0;
    const TexSlot *slot = &tslots[id];
    RcSourceRange source = {1, (uintptr_t)slot->t.mem, slot->t.L.size};
    if (!mem_mapping_range_unchanged(source.offset, source.size, slot->cpu_sample_mapping)) return 0;
    return cpu_sample_feedback_current_locked(slot, id, source, ex, selection->entry, selection->alias);
}

int vk_cpu_sample_feedback_disjoint_locked(int id, uint16_t type, const VkExec *ex) {
    return vk_cpu_sample_feedback_select_locked(id, type, ex, NULL);
}

void vk_cpu_sample_note_converted_locked(int id, const VkTexImage *selected, VkImage image, VkImageView view,
                                         VkImageViewType selected_type, const view_t *view_desc) {
    if (!selected || !image || selected->image != image || !view || id < 0 || id >= ntslots || !tslots[id].used) return;
    const TexSlot *slot = &tslots[id];
    int format = slot->t.d.format;
    if (format < NVN_FORMAT_RGBA_ASTC_4x4 || format > NVN_FORMAT_RGBA_ASTC_12x12_SRGB) return;
    const Tex *entry = (const Tex *)selected;
    if (entry->t.serial != slot->t.serial || selected->addr != (uintptr_t)slot->t.mem ||
        !entry->f.astc_bw || selected->format == entry->f.ideal || !entry->uploaded ||
        selected->gpu_owned || entry->material_writable || selected->gone) return;
    RcRegistryPosition position = vk_exec_resource_position();
    if (!rc_registry_position_valid(position)) return;
    const TextureMaterial *material = entry->material;
    const MaterialSource *provider = material ? material->provider : NULL;
    int retained = provider && material->ready && material->resident.image == image &&
        rc_input_exact(&material->input) && provider->recipe.d.format == format;
    // Startup and later route windows have separate bounded budgets.
    uint64_t frame = frames_now();
    static uint8_t reported[16][2]; // Metadata only, under the texture lock.
    unsigned window = frame / 300 < 15 ? (unsigned)(frame / 300) : 15;
    static int layered_observer;
    if (!layered_observer) layered_observer = rt_knob("CONVERTED_LAYER_OBS", "0") ? 2 : 1;
    if (layered_observer == 2 && selected->layers > 1 && slot->t.L.size > MATERIAL_SNAPSHOT_LIMIT) {
        enum { SAMPLES_PER_WINDOW = 4 };
        static struct { uint64_t registration; VkImageViewType type; } layers[16][SAMPLES_PER_WINDOW];
        static uint8_t layer_count[16];
        unsigned count = layer_count[window];
        uint64_t registration = sinfo[id] >> 16;
        unsigned index = 0;
        while (index < count && (layers[window][index].registration != registration ||
                                 layers[window][index].type != selected_type)) index++;
        if (index == count && count < SAMPLES_PER_WINDOW) {
            layers[window][count].registration = registration;
            layers[window][count].type = selected_type;
            layer_count[window]++;
            rt_log("resource-core converted-layer selected frame=%llu scene=%llu ordinal=%llu registration=%llu "
                   "nvn_format=%d format=%u target=%u view_type=%u image_view_type=%u width=%u height=%u "
                   "depth=%u layers=%u mips=%u skip=%u bytes=%llu retained=%d image=%#llx view=%#llx "
                   "authored_view_base=%u authored_view_levels=%u authored_view_layer=%u authored_view_layers=%u",
                (unsigned long long)frame, (unsigned long long)position.scene, (unsigned long long)position.ordinal,
                (unsigned long long)registration, format, selected->format, slot->t.d.target, selected_type,
                selected->view_type, selected->width, selected->height, slot->t.d.depth, selected->layers,
                selected->levels, selected->skip, (unsigned long long)slot->t.L.size, retained,
                (unsigned long long)(uintptr_t)image, (unsigned long long)(uintptr_t)view,
                view_desc && view_desc->set_levels ? view_desc->base_level : 0,
                view_desc && view_desc->set_levels ? view_desc->nlevels : 0,
                view_desc && view_desc->set_layers ? view_desc->min_layer : 0,
                view_desc && view_desc->set_layers ? view_desc->nlayers : 0);
        }
    }
    if (reported[window][retained] >= 4) return;
    reported[window][retained]++;
    rt_log("resource-core converted-sample selected frame=%llu scene=%llu ordinal=%llu slot=%d serial=%llu "
           "registration=%llu nvn_format=%d format=%u image=%#llx view=%#llx width=%u height=%u mips=%u "
           "layers=%u skip=%u immutable_provider=%d payload=%llu",
        (unsigned long long)frames_now(), (unsigned long long)position.scene, (unsigned long long)position.ordinal,
        id, (unsigned long long)slot->t.serial, (unsigned long long)(sinfo[id] >> 16), format, selected->format,
        (unsigned long long)(uintptr_t)image, (unsigned long long)(uintptr_t)view, selected->width,
        selected->height, selected->levels, selected->layers, selected->skip, retained,
        (unsigned long long)(retained ? material->input.payload : 0));
}

static int cpu_sample_range_contains(RtRange region, uint64_t address, uint64_t size) {
    return address >= region.base && address - region.base < region.size &&
        size <= region.size - (address - region.base);
}

static CpuSampleReason cpu_sample_backing(const VkCpuSampleRead *read, VkMemSpan *span) {
    const RtGuestLayout *layout = mem_layout();
    // The original import must cover ordinary address-backed guest memory. A moved stack source is unreadable
    // under mem_read_hold. Its destination, module storage and mapped NVN aliases lie outside this class.
    if (!cpu_sample_range_contains(layout->heap, read->address, read->size) &&
        !cpu_sample_range_contains(layout->alias, read->address, read->size)) return CPU_SAMPLE_GUEST_REGION;
    if (!mem_mapping_range_unchanged(read->address, read->size, read->mapping)) return CPU_SAMPLE_REMAP;
    if (!mem_protection_range_unchanged(read->address, read->size, read->protection)) return CPU_SAMPLE_PROTECTION;
    if (!vk_mem_lookup(read->address, read->size, span)) return CPU_SAMPLE_POOL_MISSING;
    if (vk_mem_cpu_visible_span(span, read->address, read->size)) return CPU_SAMPLE_RAW_IMPORT;
    return span->pool && !span->alloc && vk_mem_shadow_storage() ? CPU_SAMPLE_SHADOW : CPU_SAMPLE_POOL_NOT_RAW;
}

static int cpu_sample_capture_bytes(const VkCpuSampleRead *read, uint64_t *block, uint8_t *full) {
    if (!mem_read_hold(read->address, read->size)) return 0;
    int current = mem_mapping_range_unchanged(read->address, read->size, read->mapping) &&
        mem_protection_range_unchanged(read->address, read->size, read->protection);
    if (current) {
        // The first block is at byte zero in both pitched and block-linear level zero. Capture the bytes used by
        // the sampler with one aligned load. A mapping hold permits CPU stores. Padding belongs to the saved
        // upload recipe and cannot change the sampled texel.
        if (block) *block = __atomic_load_n((const uint64_t *)(uintptr_t)read->address, __ATOMIC_RELAXED);
        if (full) {
            memcpy(full, (const void *)(uintptr_t)read->address, (size_t)read->size);
            if (block) memcpy(full, block, sizeof *block);
        }
    }
    mem_read_release();
    return current;
}

static int cpu_sample_read_permitted(const VkCpuSampleRead *read, const RcRegistryReadObservation *original) {
    RcRegistryReadObservation current;
    return vk_exec_effects_read_allowed(read->address, read->size) &&
        rc_registry_read_revalidate(rc_registry_runtime(), original, submit_epoch,
            vk_exec_resource_position(), &current) == RC_REGISTRY_OK;
}

struct VkCpuSampleRetryHold { TextureMaterialUse use; };

void vk_cpu_sample_release_locked(VkCpuSampleRead *read) {
    if (read->source.id) rc_registry_source_release(rc_registry_runtime(), &read->source);
    if (read->retry_hold) {
        texture_material_require(texture_material_use_cancel(&read->retry_hold->use));
        free(read->retry_hold);
    }
    *read = (VkCpuSampleRead){0};
}

static int cpu_sample_replace_raw(Tex *entry, VkConversionRefusal *refusal) {
    const ImgKey *key = &entry->ik;
    VkImageCreateInfo create = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = key->flags, .imageType = key->type, .format = key->format,
        .extent = {key->w, key->h, key->d}, .mipLevels = key->levels, .arrayLayers = key->layers,
        .samples = key->samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = key->usage,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocation allocation = NULL;
    VkImage image = suballoc_image(vk_ctx(), &create, &allocation);
    if (!image && vma_image_prepare(vk_ctx(), &create, key, &image, &allocation,
                                    "CPU sample replacement", refusal) != VK_SUCCESS) return 0;
    VmaAllocationInfo properties;
    vmaGetAllocationInfo(vk_ctx()->vma, allocation, &properties);
    VkImage old_image = entry->pub.image;
    VmaAllocation old_allocation = entry->alloc;
    image_owner_replaced(entry, image);
    entry->pub.image = image;
    entry->alloc = allocation;
    entry->bytes = properties.size;
    entry->uploaded = 0;
    entry->reused = entry->reusable = 0;
    init_image(entry, vk_upload_begin());
    vk_upload_end();
    if (old_image) {
        vk_exec_image_gone(old_image);
        vk_defer_image(old_image, old_allocation);
    }
    if (!entry->detached_read) tex_gen_bump(entry->key.addr);
    return 1;
}

static int cpu_sample_commit_capture(VkCpuSampleRead *read, const TextureSourceAuthority *authority) {
    if (source_capture_next == UINT64_MAX) rt_fatal("vk: source capture identity exhausted");
    uint64_t id = ++source_capture_next;
    RcPreparedInput input = {id, id, 1, id, RC_PROVIDER_CAPTURE};
    return rc_registry_read_commit(rc_registry_runtime(), &authority->ordered, &input, &read->version) == RC_REGISTRY_OK;
}

static void cpu_sample_conversion_event(const VkCpuSampleRead *read, const char *state) {
    // Rare even under resource pressure. Reserve the evidence for actual failed preparation or retry.
    static unsigned reports;
    if (reports >= 64) return;
    reports++;
    static const char *const names[] = {"reuse", "upload", "restore"};
    rt_log("resource-core cpu-sample %s frame=%llu scene=%llu ordinal=%llu slot=%d version=%llu payload=%llu "
           "preparation=%s nvn_format=%u",
           state, (unsigned long long)frames_now(), (unsigned long long)read->position.scene,
           (unsigned long long)read->position.ordinal, read->slot, (unsigned long long)read->version.id,
           (unsigned long long)read->version.input.payload, names[read->material_path],
           read->nvn_format);
}

static int vk_cpu_sample_cancel_locked(VkCpuSampleRead *read) {
    cpu_sample_conversion_event(read, "conversion-canceled");
    vk_texture_deferred_take(); // This operation's captured read was canceled and must not be replayed.
    vk_cpu_sample_release_locked(read);
    return VK_CPU_SAMPLE_CANCELED;
}

static int cpu_sample_uploaded(const Tex *entry, const VkCpuSampleRead *read) {
    return entry->uploaded && !entry->up_retry && entry->material && entry->material->ready &&
        entry->material->provider && rc_input_equal(&entry->material->input, &read->version.input);
}

#include "vk_converted_retry.inc"
#include "vk_texture_layer_capture.h"

static struct {
    uint64_t captures, capture_bytes, ready, recipe, prior_authority, digest_equal, checked_bytes;
    uint64_t equal, equal_bytes, changed_authority, limited;
} reupload_proof;

static void cpu_sample_reupload_report(uint64_t frame) {
    if (!reupload_proof.captures) return;
    rt_log("resource-core reupload proof frame=%llu captures=%llu bytes=%llu old_ready=%llu recipe=%llu "
           "same_authority=%llu digest_equal=%llu compared_bytes=%llu byte_equal=%llu equal_bytes=%llu "
           "equal_changed_authority=%llu limited=%llu",
        (unsigned long long)frame, (unsigned long long)reupload_proof.captures,
        (unsigned long long)reupload_proof.capture_bytes, (unsigned long long)reupload_proof.ready,
        (unsigned long long)reupload_proof.recipe, (unsigned long long)reupload_proof.prior_authority,
        (unsigned long long)reupload_proof.digest_equal, (unsigned long long)reupload_proof.checked_bytes,
        (unsigned long long)reupload_proof.equal, (unsigned long long)reupload_proof.equal_bytes,
        (unsigned long long)reupload_proof.changed_authority, (unsigned long long)reupload_proof.limited);
    memset(&reupload_proof, 0, sizeof reupload_proof);
}

static void cpu_sample_reupload_observe(const Tex *entry, const VkCpuSampleRead *read,
                                       const TextureSourceAuthority *authority, const uint8_t *bytes) {
    static int enabled = -1;
    if (enabled < 0) enabled = rt_knob("REUPLOAD_PROOF", "0") != 0;
    if (!enabled || !entry->uploaded) return;
    reupload_proof.captures++;
    reupload_proof.capture_bytes += read->size;
    const TextureMaterial *material = entry->material;
    const MaterialSource *old = material ? material->provider : NULL;
    if (!old || !old->bytes || old->segmented || !material->ready || !material->resident.instance ||
        !entry->pub.image || material->resident.image != entry->pub.image ||
        material->resident.instance->value.image != entry->pub.image ||
        !material->resident.instance->upload_sequence || !rc_input_exact(&material->input) ||
        !rc_input_equal(&old->version.input, &material->input)) return;
    reupload_proof.ready++;
    TexKey recipe;
    make_key(&old->recipe, &recipe);
    recipe.addr = entry->key.addr;
    if (old->size != read->size || old->recipe.L.size != read->size ||
        memcmp(&recipe, &entry->key, sizeof recipe) ||
        memcmp(&old->intent, &entry->material_intent, sizeof old->intent) ||
        old->representation.format != entry->pub.format || old->format.vk != entry->f.vk ||
        (read->astc_policy && !material_astc_source_matches(entry, material, old, read->astc_policy))) return;
    reupload_proof.recipe++;
    TextureSourceAuthority prior = {.ordered = old->version.origin};
    int same_authority = texture_authority_same(&prior, authority);
    reupload_proof.prior_authority += (uint64_t)same_authority;
    if (memcmp(old->digest, entry->source_digest, sizeof old->digest)) return;
    reupload_proof.digest_equal++;
    // The capture and hash already belong to the regular upload path. Bound additional exact comparisons
    // per reporting window, and leave the existing immutable publication and copy untouched.
    if (read->size > (UINT64_C(16) << 20) - reupload_proof.checked_bytes) {
        reupload_proof.limited++;
        return;
    }
    reupload_proof.checked_bytes += read->size;
    if (memcmp(old->bytes, bytes, (size_t)read->size)) return;
    reupload_proof.equal++;
    reupload_proof.equal_bytes += read->size;
    reupload_proof.changed_authority += (uint64_t)!same_authority;
}
static int cpu_sample_upload(Tex **selected, Tex *frozen, VkCpuSampleRead *read,
                             const TextureSourceObservation *observation, const uint8_t *captured,
                             const TextureSourceAuthority *authority) {
    Tex *entry = *selected;
    if (captured && !cpu_sample_commit_capture(read, authority)) return 0;
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = read->size;
    RcBudgetTicket budget = {0};
    if (resource_core_budget_reserve(RC_BUDGET_SNAPSHOT, 1, &cost, &budget) != RC_ADMISSION_OK &&
        (!content_drop_providers(read->size) ||
         resource_core_budget_reserve(RC_BUDGET_SNAPSHOT, 1, &cost, &budget) != RC_ADMISSION_OK)) return 0;
    uint8_t *bytes = malloc((size_t)read->size);
    if (!bytes) {
        resource_core_budget_cancel(&budget);
        return 0;
    }
    if (!rc_admission_accounted(resource_core_budget_materialize(&budget, &cost)))
        rt_fatal("vk: CPU sample capture admission settlement failed");
    if (captured) memcpy(bytes, captured, (size_t)read->size);
    else if (!cpu_sample_capture_bytes(read, NULL, bytes) || !cpu_sample_read_permitted(read, &authority->ordered) ||
             !cpu_sample_commit_capture(read, authority)) goto discard;
    // A legacy raw image may still have readers. Install a different allocation before writing. Already-versioned
    // images detach through upload's content_write_begin, which gives their old readers the same lifetime contract.
    int replace = entry->uploaded && !entry->material;
    if (replace && !read->astc_policy && !read->volume && (!entry->alloc || !cpu_sample_replace_raw(entry, NULL))) goto discard;
    entry->source_copy = bytes;
    entry->source_copy_size = read->size;
    entry->source_copy_stamp = observation->stamp;
    entry->source_copy_authority = *authority;
    entry->source_copy_version = read->version;
    entry->source_budget = budget;
    material_snapshot_bytes += read->size;
    blake3_hasher hash;
    blake3_hasher_init(&hash);
    blake3_hasher_update(&hash, bytes, (size_t)read->size);
    blake3_hasher_finalize(&hash, entry->source_digest, sizeof entry->source_digest);
    cpu_sample_reupload_observe(entry, read, authority, bytes);
    entry->source_digest_valid = 1;
    if (!read->astc_policy && !read->volume) {
        upload(entry, NULL, 0, observation);
        return cpu_sample_uploaded(entry, read);
    }
    VkConversionRefusal refusal = {.result = VK_NOT_READY};
    if (!replace || (entry->alloc && cpu_sample_replace_raw(entry, &refusal))) {
        entry->source_digest_valid = 1;
        upload_mode(entry, NULL, 0, observation, &refusal);
        if (cpu_sample_uploaded(entry, read)) return 1;
    }
    if (!entry->source_copy || refusal.result == VK_SUCCESS)
        cpu_sample_conversion_failed(read, VK_ERROR_OUT_OF_HOST_MEMORY, "exact material publication failed");
    return cpu_sample_retry_upload(selected, frozen, read, observation, &refusal);

discard:
    free(bytes);
    resource_core_budget_retire(&budget);
    resource_core_budget_destroyed(&budget);
    return 0;
}

static int cpu_sample_volume_bytes_match(const Tex *entry, const VkCpuSampleRead *read, const MaterialSource *provider,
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

static int cpu_sample_reuse_provider(const VkCpuSampleRead *read, const MaterialSource *provider, int source_state) {
    if (!provider) return 0;
    // This lone block is cheap enough to check even when the normal freshness scope retains the earlier stamp.
    if (read->exact_block)
        return mem_mapping_range_unchanged(read->address, read->size, provider->stamp.mapping) &&
            !memcmp(provider->bytes, &read->block, sizeof read->block);
    return source_state == TEX_SOURCE_CLEAN;
}

static const MaterialSource *cpu_sample_provider(const Tex *entry, const VkCpuSampleRead *read) {
    const TextureMaterial *material = entry->material;
    const MaterialSource *provider = material ? material->provider : NULL;
    if (!provider || !material->ready || provider->size != read->size || !rc_input_exact(&material->input)) return NULL;
    if (read->astc_policy && !material_astc_source_matches(entry, material, provider, read->astc_policy)) return NULL;
    if (read->exact_block) return provider;
    // A detached volume may compare its retained original against a fresh, authorized observation.
    // A new registration or tiled recipe cannot inherit the previous volume's payload.
    if (read->volume && !material->resident.image && !entry->pub.image && provider->bytes &&
        provider->recipe.serial == read->serial &&
        mem_mapping_range_unchanged(read->address, read->size, provider->stamp.mapping) &&
        mem_protection_range_unchanged(read->address, read->size, provider->stamp.protection) &&
        !memcmp(&provider->recipe.d, &entry->t.d, sizeof entry->t.d) &&
        provider->recipe.has_layout == entry->t.has_layout &&
        !memcmp(provider->recipe.layout, entry->t.layout, sizeof entry->t.layout)) return provider;
    // Eviction clears the resident association's version. The provider still owns its original immutable input,
    // but a different source at the same address cannot borrow that provider's prior registration proof.
    if (!texture_source_stamp_valid(&entry->source_stamp)) return NULL;
    const RcRegistryReadVersion *association = entry->material_version.id ? &entry->material_version :
        material->resident.image && (entry->pub.image || !provider->segmented) ? NULL : &provider->version;
    if (!association || !association->id || !rc_input_equal(&association->input, &material->input)) return NULL;
    TextureSourceAuthority origin = {.ordered = association->origin};
    if (!texture_authority_same(&origin, &entry->source_committed_authority)) return NULL;
    return provider;
}

static uint64_t cpu_sample_source_reads, cpu_sample_source_reuses;
static struct {
    uint64_t candidates, hits, byte_refused, authority_refused;
    uint64_t sampled_hits, sampled_misses, hit_ns, miss_ns;
    uint64_t snapshot_hits, snapshot_checks, snapshot_hit_samples, snapshot_full_samples;
    uint64_t snapshot_hit_ns, snapshot_full_ns;
} cpu_sample_retained;

void vk_texture_source_read_counts_locked(uint64_t *reads, uint64_t *reused) {
    *reads = cpu_sample_source_reads;
    *reused = cpu_sample_source_reuses;
    rt_log("resource-core retained CPU sample frame=%llu candidates=%llu hits=%llu bytes=%llu authority=%llu "
           "sampled_hits=%llu sampled_misses=%llu hit_ns=%llu miss_ns=%llu",
        (unsigned long long)frames_now(), (unsigned long long)cpu_sample_retained.candidates,
        (unsigned long long)cpu_sample_retained.hits, (unsigned long long)cpu_sample_retained.byte_refused,
        (unsigned long long)cpu_sample_retained.authority_refused, (unsigned long long)cpu_sample_retained.sampled_hits,
        (unsigned long long)cpu_sample_retained.sampled_misses, (unsigned long long)cpu_sample_retained.hit_ns,
        (unsigned long long)cpu_sample_retained.miss_ns);
    rt_log("resource-core CPU snapshot reuse frame=%llu retained=%llu full=%llu sampled_retained=%llu sampled_full=%llu "
           "retained_ns=%llu full_ns=%llu",
        (unsigned long long)frames_now(), (unsigned long long)cpu_sample_retained.snapshot_hits,
        (unsigned long long)(cpu_sample_retained.snapshot_checks - cpu_sample_retained.snapshot_hits),
        (unsigned long long)cpu_sample_retained.snapshot_hit_samples,
        (unsigned long long)cpu_sample_retained.snapshot_full_samples,
        (unsigned long long)cpu_sample_retained.snapshot_hit_ns,
        (unsigned long long)cpu_sample_retained.snapshot_full_ns);
}

static int cpu_sample_entry_shape(const Tex *entry, const VkCpuSampleRead *read) {
    return entry->pub.levels == read->levels && entry->pub.width == read->width &&
        entry->pub.height == read->height && entry->pub.layers == read->layers &&
        entry->pub.samples == 1 && !entry->pub.skip &&
        (read->volume ? texture_cpu_volume_shape(entry) && entry->pub.depth == read->depth :
                        entry->pub.type == VK_IMAGE_TYPE_2D) &&
        (read->astc_policy ? material_astc_format_valid(&entry->f, read->astc_policy) :
                             entry->pub.format == entry->f.ideal);
}

// This path keeps the image only when the same recording already retains its immutable material.
// The registration remains owned by the texture while locked. Once acquired, the binding and a
// deferred retry depend on the recording's material hold, independent of that registration.
enum { CPU_SNAPSHOT_REFUSED, CPU_SNAPSHOT_OBSERVED, CPU_SNAPSHOT_REUSED };

static int cpu_sample_clean_snapshot(Tex *entry, const VkCpuSampleRead *read, TextureSourceStamp *stamp, int timed) {
    const typeof(entry->cpu_sample_snapshot) *saved = &entry->cpu_sample_snapshot;
    const TextureSourceStamp prior = entry->source_stamp;
    const uint64_t started = timed ? kern_now_ns() : 0;
    const int reused = saved->scene == read->position.scene && saved->epoch == submit_epoch &&
        saved->registration == entry->source_registration.id && saved->version == entry->material_version.id &&
        saved->address == read->address && saved->size == read->size &&
        saved->spans == entry->source_spans && saved->count == entry->source_count &&
        saved->prior.mapping == prior.mapping && saved->prior.protection == prior.protection &&
        saved->prior.lineage == prior.lineage && saved->prior.generation == prior.generation &&
        vk_mem_reuse_clean_texture_snapshot(read->address, read->size, submit_epoch, &saved->clean, stamp);
    int current = reused;
    if (!reused) {
        TextureSourceObservation observation;
        current = vk_mem_observe_subresources(read->address, read->size, &prior, submit_epoch,
            entry->source_spans, entry->source_count, &observation) == TEX_SOURCE_CLEAN;
        *stamp = observation.stamp;
        if (!current) entry->cpu_sample_snapshot.scene = 0;
    }
    if (route_cadence_on) {
        ++cpu_sample_retained.snapshot_checks;
        cpu_sample_retained.snapshot_hits += reused;
    }
    if (started) {
        const uint64_t elapsed = kern_now_ns() - started;
        if (reused) ++cpu_sample_retained.snapshot_hit_samples, cpu_sample_retained.snapshot_hit_ns += elapsed;
        else ++cpu_sample_retained.snapshot_full_samples, cpu_sample_retained.snapshot_full_ns += elapsed;
    }
    return reused ? CPU_SNAPSHOT_REUSED : current ? CPU_SNAPSHOT_OBSERVED : CPU_SNAPSHOT_REFUSED;
}

static int cpu_sample_read_retained(Tex *entry, RcRegistry *registry, VkCpuSampleRead *read) {
    if (!entry || entry->released || entry->t.serial != read->serial || !entry->uploaded || entry->up_retry ||
        !entry->material_version.id || !entry->source_registration.id || !entry->source_spans ||
        !entry->source_count || !texture_source_stamp_valid(&entry->source_stamp) ||
        entry->source_authority.ordered.scope != submit_epoch ||
        entry->source_authority.ordered.position.scene != read->position.scene ||
        !texture_authority_same(&entry->source_authority, &entry->source_committed_authority) ||
        !cpu_sample_entry_shape(entry, read) || !content_image_eligible(entry)) return 0;
    const MaterialSource *provider = cpu_sample_provider(entry, read);
    const TextureMaterial *material = entry->material;
    if (!provider || !rc_input_equal(&material->input, &entry->material_version.input) ||
        (read->astc_policy && provider->format.vk != entry->pub.format) ||
        !material->resident.instance || !material->resident.instance->upload_sequence || !entry->pub.image ||
        material->resident.image != entry->pub.image) return 0;
    const uint64_t fence = vk_exec_recording_fence();
    TextureUseBatch *batch = texture_use_active(fence, 0);
    if (read->position.scene != fence || !batch ||
        !texture_use_find(batch->buckets, material->resident.instance)) return 0;

    const uint64_t t0 = route_cadence_on && ++cpu_sample_retained.candidates % 127 == 0 ? kern_now_ns() : 0;
    TextureSourceStamp observation;
    const int snapshot = cpu_sample_clean_snapshot(entry, read, &observation, t0 != 0);
    int current = snapshot != CPU_SNAPSHOT_REFUSED;
    if (current && read->exact_block)
        current = cpu_sample_capture_bytes(read, &read->block, NULL) &&
            cpu_sample_reuse_provider(read, provider, TEX_SOURCE_CLEAN);
    if (!current) {
        if (route_cadence_on) ++cpu_sample_retained.byte_refused;
    } else {
        RcSourceRange range = {1, read->address, read->size};
        RcRegistryReadObservation permission;
        // The same operation already checked its own effects before reaching the retained path.
        // This permission separately checks ordered authority after the memory observation.
        current = rc_registry_source_read_retained(registry, read->serial, range, &entry->source_registration,
                &entry->source_authority.ordered, submit_epoch, read->position, &entry->material_version,
                &permission, &read->version) == RC_REGISTRY_OK;
        if (current) {
            entry->source_authority = (TextureSourceAuthority){.ordered = permission};
            entry->source_authority_stamp = observation;
            read->scope = permission.scope;
            read->observation = observation;
            if (snapshot == CPU_SNAPSHOT_OBSERVED) entry->cpu_sample_snapshot = (typeof(entry->cpu_sample_snapshot)){
                .prior = entry->source_stamp, .clean = observation, .spans = entry->source_spans,
                .scene = read->position.scene, .epoch = submit_epoch,
                .registration = entry->source_registration.id, .version = entry->material_version.id,
                .address = read->address, .size = read->size, .count = entry->source_count,
            };
            if (route_cadence_on) ++cpu_sample_retained.hits;
        } else if (route_cadence_on) ++cpu_sample_retained.authority_refused;
    }
    if (t0) {
        uint64_t elapsed = kern_now_ns() - t0;
        if (current) ++cpu_sample_retained.sampled_hits, cpu_sample_retained.hit_ns += elapsed;
        else ++cpu_sample_retained.sampled_misses, cpu_sample_retained.miss_ns += elapsed;
    }
    return current;
}

static int cpu_sample_defer(VkCpuSampleRead *read) {
    tex_deferred = 1;
    vk_cpu_sample_release_locked(read);
    return VK_TEXTURE_SAMPLE_DEFERRED;
}

static int cpu_sample_unavailable(VkCpuSampleRead *read, RcRegistryResult registry_result) {
    if (read->astc_policy || read->volume) {
        if (read->version.id) {
            if (vk_device_is_lost()) return vk_cpu_sample_cancel_locked(read);
            cpu_sample_conversion_failed(read, VK_ERROR_FORMAT_NOT_SUPPORTED, "exact material or view unavailable");
        }
        if (vk_texture_deferred()) return cpu_sample_defer(read);
        cpu_sample_reason(read, CPU_SAMPLE_UNAVAILABLE, registry_result);
        vk_cpu_sample_release_locked(read);
        return VK_TEXTURE_SAMPLE_FALLBACK;
    }
    cpu_sample_reason(read, CPU_SAMPLE_UNAVAILABLE, registry_result);
    vk_cpu_sample_release_locked(read);
    return VK_TEXTURE_SAMPLE_UNAVAILABLE;
}

static int cpu_sample_publish(TexSlot *slot, int id, int cache_slot, const TexSlot *original,
                              Tex *entry, Tex *frozen, TextureMaterial *material, int retained,
                              VkTextureSample *sample, VkCpuSampleRead *read) {
    if (!entry->uploaded || entry->up_retry || !material->provider || !material->resident.instance ||
        material->resident.image != entry->pub.image)
        return 0;
    if (read->astc_policy) {
        const MaterialSource *converted = material->provider;
        if (!retained && (!material_astc_source_matches(entry, material, converted, read->astc_policy) ||
            converted->format.vk != entry->pub.format || !rc_input_equal(&material->input, &read->version.input)))
            return 0;
        read->conversion = converted->format.astc_bc;
        read->astc_width = converted->format.astc_bw;
        read->astc_height = converted->format.astc_bh;
        read->astc_srgb = converted->format.astc_srgb;
    }
    read->format = entry->pub.format;
    read->image = entry->pub.image;
    read->instance = material->resident.instance->value.id;
    read->upload = material->resident.instance->upload_sequence;
    read->cutoff = ((const MaterialSource *)material->provider)->stamp;
    if (!read->upload) return 0;
    // The descriptor will be recorded before the final read check. The same batch owner retains its image across
    // replacement and rolls back on abandonment. Binding publication can reuse this exact recording ticket.
    if (!retained && (named_table_preparing || entry == frozen || (!cache_slot && pool_ctx))) content_use(entry);
    if (entry == frozen || !cache_slot) {
        // The owner of this binding keeps a copy of the selected view metadata through recording.
        read->exact_image = entry->pub;
        sample->image = &read->exact_image;
        int has_view;
        slot_result_view(original, entry, &sample->view, &has_view);
        sample->has_view = has_view;
        if (entry == frozen) cpu_sample_detached_dispose(frozen);
        else if (!pool_ctx) touch(entry);
        cpu_sample_reason(read, CPU_SAMPLE_RAW_IMPORT, RC_REGISTRY_OK);
        return 1;
    }
    touch(entry);
    slot->ce = entry;
    slot->cgen = agen[sinfo[id] & 0xffff];
    slot->cepoch = submit_epoch;
    slot->sample_owned = 1;
    slot->cheld = slot->cwant = 0;
    int has_view;
    slot_result_view(slot, entry, &slot->cview, &has_view);
    slot->chas_view = (uint8_t)has_view;
    sample_result(slot, sample);
    cpu_sample_reason(read, CPU_SAMPLE_RAW_IMPORT, RC_REGISTRY_OK);
    return 1;
}

// Only acquisition can allocate a replacement or detached texture. Keep their stack storage out of the
// retained path after it has checked the current source bytes and ordered permission on the active batch.
static __attribute__((noinline)) int cpu_sample_acquire_locked(TexSlot *slot, int id, int cache_slot,
    Tex *entry, RcRegistry *registry, const TextureLayerPlan *stripes, VkTextureSample *sample, VkCpuSampleRead *read) {
    TexSlot original = *slot;
    Tex frozen;
    const RcRegistryPosition position = read->position;
    const RcSourceRange range = {1, read->address, read->size};
    RcRegistryResult registry_result;
    CpuSampleReason reason;
    RcRegistryReadObservation prepared;
    int reused_lease = entry && !entry->released && !entry->retiring && entry->t.serial == read->serial &&
        !nvn_gpu_only(read->address) &&
        !(entry->t.pool_flags & (NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) &&
        entry->source_handle.id == entry->source_registration.handle.id &&
        entry->source_handle.index == entry->source_registration.handle.index &&
        rc_registry_source_read_reuse(registry, read->serial, range, &entry->source_registration,
            &entry->source_authority.ordered, submit_epoch, position, &read->source, &prepared) == RC_REGISTRY_OK;
    if (route_cadence_on) cpu_sample_source_reuses += reused_lease;
    registry_result = reused_lease ? RC_REGISTRY_OK :
        rc_registry_source_acquire(registry, read->serial, range, &read->source);
    if (registry_result != RC_REGISTRY_OK) {
        reason = CPU_SAMPLE_REGISTRY_LEASE;
        goto compatibility;
    }

    if (!entry || entry->released || entry->retiring || entry->t.serial != read->serial) {
        if (vk_exec_turn_due()) goto deferred;
        cpu_sample_creating = 1;
        entry = entry_of(&slot->t);
        cpu_sample_creating = 0;
    }
    if (!entry) goto unavailable;
    if (!cpu_sample_entry_shape(entry, read)) {
        reason = CPU_SAMPLE_SOURCE_UNCERTAIN;
        goto compatibility;
    }
    if (read->astc_policy && entry->material && entry->material->provider &&
        !material_astc_source_matches(entry, entry->material, entry->material->provider, read->astc_policy)) {
        reason = CPU_SAMPLE_CONVERTED_RECIPE;
        goto compatibility;
    }
    if (entry->source_registration.id && (entry->source_handle.id != read->source.handle.id ||
        entry->source_handle.index != read->source.handle.index)) source_registration_release(entry);

    TextureMaterial *material = entry->material;
    const MaterialSource *provider = cpu_sample_provider(entry, read);
    TextureSourceStamp prior = provider && !read->exact_block ? entry->source_stamp : (TextureSourceStamp){0};
    TextureSourceObservation observation;
    cpu_sample_source_result = RC_REGISTRY_INVALID;
    cpu_sample_observing = 1;
    // The prepared observation covered this source registration and position. The page tracker still
    // checks it for guest stores, and source_observe_acquired checks authority again afterward.
    int source_state = source_observe_acquired(entry, texture_source_stamp_valid(&prior) ? &prior : NULL,
        &observation, reused_lease ? &prepared : NULL);
    cpu_sample_observing = 0;
    registry_result = cpu_sample_source_result;
    const TextureSourceAuthority authority = entry->source_authority;
    uint8_t captured[CPU_SAMPLE_BLOCK_STORAGE];
    if (entry->source_blocked || !content_image_eligible(entry)) {
        reason = registry_result == RC_REGISTRY_BLOCKED ? CPU_SAMPLE_EARLIER_PRODUCER : CPU_SAMPLE_SOURCE_UNCERTAIN;
        goto compatibility;
    }
    if (!texture_source_stamp_valid(&observation.stamp)) {
        reason = CPU_SAMPLE_UNTRACKED;
        goto compatibility;
    }
    read->observation = observation.stamp;
    read->scope = authority.ordered.scope;
    if (read->exact_block && !cpu_sample_capture_bytes(read, &read->block, captured)) {
        reason = CPU_SAMPLE_CAPTURE_REFUSED;
        goto compatibility;
    }
    if (!cpu_sample_read_permitted(read, &authority.ordered)) {
        reason = CPU_SAMPLE_READ_STALE;
        goto compatibility;
    }

    int detached_volume = read->volume && provider && !material->resident.image;
    int reuse_provider = detached_volume ? cpu_sample_volume_bytes_match(entry, read, provider, &observation, &authority) :
        cpu_sample_reuse_provider(read, provider, source_state);
    if (!reuse_provider) {
        if (vk_exec_turn_due()) goto deferred;
        content_source_discard(entry);
        read->material_path = 1;
        int uploaded = read->segmented ?
            cpu_sample_layer_upload(&entry, &frozen, read, &observation, &authority, stripes,
                provider && provider->stripes ? entry->material->provider : NULL) :
            cpu_sample_upload(&entry, &frozen, read, &observation, read->exact_block ? captured : NULL, &authority);
        if (!uploaded) goto unavailable;
        material = entry->material;
    } else {
        if (!entry->pub.image && vk_exec_turn_due()) goto deferred;
        registry_result = rc_registry_read_commit(registry, &authority.ordered, &material->input, &read->version);
        if (registry_result != RC_REGISTRY_OK) {
            reason = CPU_SAMPLE_READ_STALE;
            goto compatibility;
        }
        if (!entry->pub.image || !material->resident.image) {
            read->material_path = 2;
            // Reconstruct the already acquired version from its owned upload recipe.
            const TextureSourceStamp *stamp = read->exact_block ? NULL : &observation.stamp;
            VkConversionRefusal refusal;
            int exact_retry = read->astc_policy || read->volume;
            if (!content_restore_mode(entry, material, stamp, exact_retry ? &refusal : NULL)) {
                if (!exact_retry || !cpu_sample_retry_restore(&entry, &frozen, material, read, &refusal))
                    goto unavailable;
            }
        }
    }
    if (cpu_sample_publish(slot, id, cache_slot, &original, entry, &frozen, material, 0, sample, read))
        return VK_TEXTURE_SAMPLE_READY;

unavailable:
    if (entry == &frozen) cpu_sample_detached_dispose(&frozen);
    return cpu_sample_unavailable(read, registry_result);
deferred:
    return cpu_sample_defer(read);
compatibility:
    cpu_sample_reason(read, reason, registry_result);
    vk_cpu_sample_release_locked(read);
    return VK_TEXTURE_SAMPLE_FALLBACK;
}

static int cpu_sample_prepare_slot_locked(TexSlot *slot, int id, uint64_t registration, int cache_slot,
                                          const VkCpuSampleSelection *selection, VkTextureSample *sample,
                                          VkCpuSampleRead *read) {
    *sample = (VkTextureSample){0};
    *read = (VkCpuSampleRead){0};
    RcRegistryPosition position = vk_exec_resource_position();
    if (!vk_exec_recording_fence() || !rc_registry_position_valid(position)) return VK_TEXTURE_SAMPLE_FALLBACK;
    read->slot = id;
    read->position = position;
    read->registration = registration;
    read->serial = slot->t.serial;
    read->address = (uintptr_t)slot->t.mem;
    read->size = slot->t.L.size;
    read->mapping = slot->cpu_sample_mapping;
    read->protection = mem_protection_serial();
    read->nvn_format = slot->t.d.format;
    read->astc_policy = slot->cpu_sample_astc_policy;
    read->volume = slot->t.d.target == NVN_TEXTURE_TARGET_3D;
    read->depth = read->volume ? slot->t.d.depth : 1;
    // Enter the operation's ordered turn before acquiring any converted read, including a clean reuse.
    // A later binding in this command must not force a replay of its already acquired original source.
    if ((read->astc_policy || read->volume) && vk_exec_turn_due()) return cpu_sample_defer(read);
    read->width = slot->t.d.width;
    read->height = slot->t.d.height;
    read->levels = umax(slot->t.d.levels, 1);
    read->layers = slot->t.L.layers;
    TextureLayerPlan stripes;
    read->segmented = read->astc_policy && texture_layer_plan(&slot->t, &stripes);
    read->exact_block = cpu_sample_exact_block(&slot->t);
    CpuSampleReason reason;
    VkCpuSampleSelection selected = selection ? *selection : cpu_sample_source_selection_locked(slot, id, 0);
    Tex *entry = selected.entry, *alias = selected.alias;
    if ((alias && (alias != entry || alias->next_at)) || (entry &&
        (entry->pub.gpu_owned || entry->gpu_dirty || entry->material_writable || entry->superseded || entry->overwritten))) {
        reason = CPU_SAMPLE_ADDRESS_ALIAS;
        goto compatibility;
    }
    VkMemSpan span = {0};
    reason = cpu_sample_backing(read, &span);
    read->backing_buffer = span.buffer;
    read->backing_offset = span.offset;
    if (reason != CPU_SAMPLE_RAW_IMPORT) goto compatibility;
    if (!vk_exec_effects_read_allowed(read->address, read->size)) {
        reason = CPU_SAMPLE_SAME_OPERATION_WRITER;
        goto compatibility;
    }
    RcRegistry *registry = rc_registry_runtime();
    if (route_cadence_on) ++cpu_sample_source_reads;
    if (cache_slot && cpu_sample_read_retained(entry, registry, read)) {
        if (cpu_sample_publish(slot, id, 1, NULL, entry, NULL, entry->material, 1, sample, read))
            return VK_TEXTURE_SAMPLE_READY;
        return cpu_sample_unavailable(read, RC_REGISTRY_INVALID);
    }
    return cpu_sample_acquire_locked(slot, id, cache_slot, entry, registry, &stripes, sample, read);

compatibility:
    cpu_sample_reason(read, reason, RC_REGISTRY_INVALID);
    vk_cpu_sample_release_locked(read);
    return VK_TEXTURE_SAMPLE_FALLBACK;
}

int vk_cpu_sample_prepare_selected_locked(int id, const VkCpuSampleSelection *selection,
                                          VkTextureSample *sample, VkCpuSampleRead *read) {
    if (!vk_cpu_sample_candidate_locked(id)) {
        *sample = (VkTextureSample){0};
        *read = (VkCpuSampleRead){0};
        return VK_TEXTURE_SAMPLE_FALLBACK;
    }
    return cpu_sample_prepare_slot_locked(&tslots[id], id, sinfo[id] >> 16, 1, selection, sample, read);
}

int vk_cpu_sample_prepare_locked(int id, VkTextureSample *sample, VkCpuSampleRead *read) {
    return vk_cpu_sample_prepare_selected_locked(id, NULL, sample, read);
}

static int cpu_sample_read_matches_at(const VkCpuSampleRead *read, uint64_t fence, RcRegistryPosition position,
                                      const TextureMaterialInstance *instance) {
    if (!read->version.id || !read->view || read->position.scene != fence ||
        rc_registry_position_compare(read->position, position)) return 0;
    return instance && instance->value.image == read->image && instance->value.id == read->instance &&
        instance->upload_sequence == read->upload && rc_input_equal(&instance->material->input, &read->version.input) &&
        (!read->astc_policy || instance->material->key.format == read->format);
}

static int cpu_sample_read_matches(const VkCpuSampleRead *read, uint64_t fence, const TextureMaterialInstance *instance) {
    return cpu_sample_read_matches_at(read, fence, vk_exec_resource_position(), instance);
}

int vk_cpu_sample_recordable_span_locked(const void *reads, uint32_t count, size_t stride) {
    if (!count) return 1;
    const uint64_t fence = vk_exec_recording_fence();
    const RcRegistryPosition position = vk_exec_resource_position();
    const TextureUseBatch *batch = texture_use_active(fence, 0);
    if (!batch) return 0;
    // The lock keeps the recording batch and image map stable for the complete operation. Descriptor-specific
    // identity checks still run, even when adjacent bindings share the same acquired image and use ticket.
    const TextureMaterialInstance *instance = NULL;
    const uint8_t *cursor = reads;
    for (uint32_t i = 0; i < count; ++i, cursor += stride) {
        const VkCpuSampleRead *read = (const VkCpuSampleRead *)cursor;
        if (!instance || instance->value.image != read->image) {
            instance = content_use_image_find(read->image);
            if (!instance || !texture_use_find(batch->buckets, instance)) return 0;
        }
        if (!cpu_sample_read_matches_at(read, fence, position, instance)) return 0;
    }
    return 1;
}

int vk_cpu_sample_retry_pin_locked(VkCpuSampleRead *read) {
    const uint64_t fence = vk_exec_recording_fence();
    if (read->retry_hold) return cpu_sample_read_matches(read, fence, read->retry_hold->use.instance);
    TextureMaterialInstance *instance = content_use_image_find(read->image);
    TextureUseBatch *batch = texture_use_active(fence, 0);
    if (!cpu_sample_read_matches(read, fence, instance) || !batch) return 0;
    TextureUseNode *node = texture_use_find(batch->buckets, instance);
    if (!node) return 0;
    // The earlier part can seal and complete before this operation retries. Keep a stable ticket for its
    // exact image independently of either part, without relocating the ticket when the draw list grows.
    struct VkCpuSampleRetryHold *hold = calloc(1, sizeof *hold);
    if (!hold) rt_fatal("vk: allocating deferred CPU texture material");
    texture_material_require(texture_material_use_fork(&node->use, &hold->use));
    read->retry_hold = hold;
    return 1;
}

int vk_cpu_sample_retry_record_locked(const VkCpuSampleRead *read) {
    if (!read->retry_hold) return 0;
    const uint64_t fence = vk_exec_recording_fence();
    const TextureMaterialUse *hold = &read->retry_hold->use;
    if (!cpu_sample_read_matches(read, fence, hold->instance)) return 0;
    TextureUseBatch *batch = texture_use_active(fence, 1);
    if (!batch) return 0;
    texture_batch_insert(batch, hold->instance, hold);
    return 1;
}
