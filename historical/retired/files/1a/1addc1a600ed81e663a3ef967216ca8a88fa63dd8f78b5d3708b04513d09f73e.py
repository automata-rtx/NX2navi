from difflib import unified_diff
from hashlib import sha256
import json
from pathlib import Path

root = Path.cwd()
out = root / "build/private-present-writer-version"
changed = {}
diff = []

def replace(source, old, new):
    assert source.count(old) == 1, old
    return source.replace(old, new)

def rewrite(name, edit):
    path = root / name
    before = path.read_bytes()
    text = before.decode("utf-8").replace("\r\n", "\n")
    after = edit(text)
    assert text != after
    dest = out / "edited" / name
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_bytes(after.encode())
    changed[name] = {"before": sha256(before).hexdigest(), "after_lf": sha256(dest.read_bytes()).hexdigest()}
    diff.extend(unified_diff(text.splitlines(True), after.splitlines(True), fromfile="a/" + name, tofile="b/" + name))

def header(s):
    s = replace(s, """} VkTexImage;
// Capture the selected physical image""", """} VkTexImage;

typedef struct {
    VkImage image;
    RcRegistryPosition writer;
    uint64_t revision, serial, address, bytes;
    uint32_t uploads;
    VkFormat format;
    VkImageAspectFlags aspect;
    VkImageType type;
    VkImageViewType view_type;
    uint32_t width, height, depth, levels, layers, samples;
    uint8_t skip;
} VkTexturePresentVersion;

// The receipt is immutable. The writer receipt separately reports actual native queue acceptance.
int vk_texture_present_writer_version(const VkTexturePresentSource *, VkImage, VkTexturePresentVersion *);
int vk_texture_present_writer_handed(const VkTexturePresentSource *);

// Capture the selected physical image""")
    s = replace(s, """} VkPinnedTextureWrite;
void vk_texture_pinned_write_capture""", """} VkPinnedTextureWrite;
// Fork the exact pinned destination after its actual write has been recorded.
VkTexturePresentSource *vk_texture_present_retain_pinned_image(const VkPinnedTextureWrite *, VkImage);
void vk_texture_pinned_write_capture""")
    s = replace(s, """void vk_texture_alias_target_record_replacement(VkTextureAliasRead *);""", """void vk_texture_alias_target_record_replacement(VkTextureAliasRead *);
VkTexturePresentSource *vk_texture_alias_target_record_replacement_present(VkTextureAliasRead *);""")
    return replace(s, """int vk_texture_render_target_loaded_written(VkImage, uint64_t, VkTextureAliasRead *seed); // direct native attachment actually changed""", """int vk_texture_render_target_loaded_written(VkImage, uint64_t, VkTextureAliasRead *seed); // direct native attachment actually changed
// The optional receipt belongs to the image actually written and does not select a new destination.
int vk_texture_render_target_written_present(VkImage, uint64_t, int loaded, VkTextureAliasRead *, VkTexturePresentSource **);""")

def uses(s):
    s = replace(s, """enum { TEXTURE_BATCH_RECORDING, TEXTURE_BATCH_SEALED, TEXTURE_BATCH_HANDED, TEXTURE_BATCH_ABANDONED };""",
"""enum { TEXTURE_BATCH_RECORDING, TEXTURE_BATCH_SEALED, TEXTURE_BATCH_HANDED, TEXTURE_BATCH_ABANDONED };
enum { TEXTURE_USE_TRY = 2 };""")
    s = replace(s, """    if (texture_uses.batches == TEXTURE_BATCH_LIMIT || texture_uses.next_batch == UINT64_MAX)
        rt_fatal("vk: recorded material-batch capacity exhausted");
    TextureUseBatch *batch = calloc(1, sizeof *batch);
    if (!batch) rt_fatal("vk: allocating recorded material batch");""",
"""    if (texture_uses.batches == TEXTURE_BATCH_LIMIT || texture_uses.next_batch == UINT64_MAX) {
        if (create == TEXTURE_USE_TRY) return NULL;
        rt_fatal("vk: recorded material-batch capacity exhausted");
    }
    TextureUseBatch *batch = calloc(1, sizeof *batch);
    if (!batch) {
        if (create == TEXTURE_USE_TRY) return NULL;
        rt_fatal("vk: allocating recorded material batch");
    }""")
    s = replace(s, """struct TextureUseBatch {
    uint64_t id, fence, upload_submitted;""", """typedef struct {
    uint32_t refs, state;
} TextureWriterHandoff;

struct TextureUseBatch {
    uint64_t id, fence, upload_submitted;
    TextureWriterHandoff *writer;""")
    s = replace(s, """static void texture_use_batch_free(TextureUseBatch *batch) {
    texture_native_uses_free""", """static void texture_writer_handoff_release(TextureWriterHandoff *writer) {
    if (writer && !__atomic_sub_fetch(&writer->refs, 1, __ATOMIC_ACQ_REL)) free(writer);
}

static void texture_use_batch_free(TextureUseBatch *batch) {
    if (batch->writer && __atomic_load_n(&batch->writer->state, __ATOMIC_ACQUIRE) == TEXTURE_BATCH_RECORDING)
        __atomic_store_n(&batch->writer->state, TEXTURE_BATCH_ABANDONED, __ATOMIC_RELEASE);
    texture_writer_handoff_release(batch->writer);
    texture_native_uses_free""")
    s = replace(s, """        __atomic_store_n(&batch->handover, TEXTURE_BATCH_SEALED, __ATOMIC_RELEASE);""",
"""        if (batch->writer) __atomic_store_n(&batch->writer->state, TEXTURE_BATCH_SEALED, __ATOMIC_RELEASE);
        __atomic_store_n(&batch->handover, TEXTURE_BATCH_SEALED, __ATOMIC_RELEASE);""")
    for status in ("HANDED", "ABANDONED"):
        anchor = f"""    if (!__atomic_compare_exchange_n(&batch->handover, &expected, TEXTURE_BATCH_{status}, 0,
                                     __ATOMIC_RELEASE, __ATOMIC_RELAXED)) abort();"""
        # Publish the small proof before publishing the state that permits freeing the batch.
        s = replace(s, anchor, f"""    if (batch->writer) __atomic_store_n(&batch->writer->state, TEXTURE_BATCH_{status}, __ATOMIC_RELEASE);
{anchor}""")
    return s

def texture(s):
    s = replace(s,
"""struct VkTexturePresentSource {
    TextureUseNode material;
    const tex_t *pin;
    VkMemoryImageHold *raw;
    VkTextureAliasRead *seed;
};""",
"""struct VkTexturePresentSource {
    TextureUseNode material;
    const tex_t *pin;
    VkMemoryImageHold *raw;
    VkTextureAliasRead *seed;
    VkTexturePresentVersion version;
    TextureWriterHandoff *writer;
};

static int image_alias_guest_mapping_current(uint64_t address, uint64_t bytes,
    const RcInterval *expected, uint32_t count);

static int present_content_version(const Tex *entry, VkImage exact, VkTexturePresentVersion *version) {
    const VkTexImage *image = &entry->pub;
    RcRegistryPosition writer = entry->native_write;
    if (image->image != exact || !exact || image->gone || !image->gpu_owned || entry->pin_detached ||
        !entry->content_revision || !entry->t.serial || !image->addr || !entry->t.L.size ||
        (!entry->alloc && !entry->bound_to) || !rc_registry_position_valid(writer) ||
        (entry->image_host_backing && !mem_backing_current(entry->image_host_backing))) return 0;
    if (entry->bound_to) {
        if (!entry->image_device_count ||
            !vk_mem_image_alias_current(exact, image->addr, entry->image_device_size, entry->bound_to,
                                        entry->image_device_intervals, entry->image_device_count)) return 0;
    } else if (entry->image_private_mapping_count) {
        if (!image_alias_guest_mapping_current(image->addr, entry->t.L.size, entry->image_private_mapping,
                                               entry->image_private_mapping_count)) return 0;
    } else if (!entry->image_host_backing) {
        return 0;
    }
    writer.ordinal |= 1;
    *version = (VkTexturePresentVersion){.image = exact, .writer = writer, .revision = entry->content_revision,
        .serial = entry->t.serial, .address = image->addr, .bytes = entry->t.L.size, .uploads = entry->n_up,
        .format = image->format, .aspect = image->aspect, .type = image->type, .view_type = image->view_type,
        .width = image->width, .height = image->height, .depth = image->depth, .levels = image->levels,
        .layers = image->layers, .samples = image->samples, .skip = image->skip};
    return 1;
}

static TextureWriterHandoff *texture_writer_handoff_capture(uint64_t fence) {
    TextureUseBatch *batch = texture_use_active(fence, TEXTURE_USE_TRY);
    if (!batch) return NULL;
    if (!batch->writer) {
        TextureWriterHandoff *writer = calloc(1, sizeof *writer);
        if (!writer) return NULL;
        writer->refs = 1;
        batch->writer = writer;
    }
    if (__atomic_load_n(&batch->writer->refs, __ATOMIC_RELAXED) == UINT32_MAX)
        rt_fatal("vk: image-writer handoff captures exhausted");
    __atomic_add_fetch(&batch->writer->refs, 1, __ATOMIC_RELAXED);
    return batch->writer;
}

static TextureWriterHandoff *present_writer_capture(VkTexturePresentVersion version) {
    RcRegistryPosition position = vk_exec_resource_position();
    if (!rc_registry_position_valid(position) || !version.image || version.writer.scene != position.scene ||
        version.writer.ordinal != (position.ordinal | 1) || position.scene != vk_exec_recording_fence()) return NULL;
    return texture_writer_handoff_capture(position.scene);
}

int vk_texture_present_writer_version(const VkTexturePresentSource *source, VkImage exact,
    VkTexturePresentVersion *version) {
    if (!source || !version || !exact || source->version.image != exact) return 0;
    *version = source->version;
    return 1;
}

int vk_texture_present_writer_handed(const VkTexturePresentSource *source) {
    return source && source->writer &&
        __atomic_load_n(&source->writer->state, __ATOMIC_ACQUIRE) == TEXTURE_BATCH_HANDED;
}""")
    s = replace(s, """
static int image_alias_guest_mapping_current(uint64_t address, uint64_t bytes, const RcInterval *expected, uint32_t count);

int vk_texture_target_loan_backing_current""", """
int vk_texture_target_loan_backing_current""")
    s = replace(s, """    } else if (present_source_retain(source, &e->pub, e)) {
        *selected = e->pub;""", """    } else if (present_source_retain(source, &e->pub, e)) {
        present_content_version(e, e->pub.image, &source->version);
        *selected = e->pub;""")
    s = replace(s, """void vk_texture_present_release(VkTexturePresentSource *source) {
    if (!source) return;""", """void vk_texture_present_release(VkTexturePresentSource *source) {
    if (!source) return;
    texture_writer_handoff_release(source->writer);""")
    s = replace(s, """static Tex *pinned_write_entry(const VkPinnedTextureWrite *capture) {""",
"""static VkTexturePresentSource *present_retain_writer(const Tex *entry, VkImage exact) {
    VkTexturePresentVersion version;
    if (!present_content_version(entry, exact, &version)) return NULL;
    VkTexturePresentSource *owner = calloc(1, sizeof *owner);
    if (!owner) return NULL;
    owner->version = version;
    owner->writer = present_writer_capture(version);
    if (!owner->writer || !present_source_retain(owner, &entry->pub, entry)) {
        texture_writer_handoff_release(owner->writer);
        free(owner);
        return NULL;
    }
    return owner;
}

VkTexturePresentSource *vk_texture_present_retain_pinned_image(const VkPinnedTextureWrite *capture, VkImage exact) {
    if (!capture || !capture->pin) return NULL;
    lock();
    VkTexturePresentSource *owner = vk_texture_pinned_write_matches_locked(capture, exact) ?
        present_retain_writer(nvn_texture_pin_attachment(capture->pin), exact) : NULL;
    unlock();
    return owner;
}

static Tex *pinned_write_entry(const VkPinnedTextureWrite *capture) {""")
    s = replace(s, """void vk_texture_alias_target_record_replacement(VkTextureAliasRead *alias) {
    lock();""",
"""static VkTexturePresentSource *alias_target_record_replacement(VkTextureAliasRead *alias, int capture) {
    lock();""")
    s = replace(s, """    if (alias->predecessor_dormant) __atomic_fetch_add(&alias_dormant_target_replacements, 1, __ATOMIC_RELAXED);
    unlock();
}

enum { MAX_BOUND_RELOCATIONS""", """    if (alias->predecessor_dormant) __atomic_fetch_add(&alias_dormant_target_replacements, 1, __ATOMIC_RELAXED);
    VkTexturePresentSource *owner = capture ? present_retain_writer(e, e->pub.image) : NULL;
    unlock();
    return owner;
}

void vk_texture_alias_target_record_replacement(VkTextureAliasRead *alias) {
    alias_target_record_replacement(alias, 0);
}

VkTexturePresentSource *vk_texture_alias_target_record_replacement_present(VkTextureAliasRead *alias) {
    return alias_target_record_replacement(alias, 1);
}

enum { MAX_BOUND_RELOCATIONS""")
    s = replace(s, """static int render_target_written(VkImage image, uint64_t addr, int loaded, VkTextureAliasRead *seed) {
    if (!image) return 0;""", """static int render_target_written(VkImage image, uint64_t addr, int loaded, VkTextureAliasRead *seed,
    VkTexturePresentSource **out) {
    if (!image) return 0;""")
    s = replace(s, """        unlock();
        return projected ? 2 : 1;""", """        if (out) *out = present_retain_writer(e, image);
        unlock();
        return projected ? 2 : 1;""")
    s = replace(s, """    return render_target_written(image, addr, 0, NULL);""", """    return render_target_written(image, addr, 0, NULL, NULL);""")
    s = replace(s, """    return render_target_written(image, addr, 1, seed);
}""", """    return render_target_written(image, addr, 1, seed, NULL);
}

int vk_texture_render_target_written_present(VkImage image, uint64_t addr, int loaded, VkTextureAliasRead *seed,
    VkTexturePresentSource **out) {
    if (out) *out = NULL;
    return render_target_written(image, addr, loaded, seed, out);
}""")
    return s

rewrite("runtime/vk.h", header)
rewrite("runtime/vk_texture_uses.h", uses)
rewrite("runtime/vk_texture.c", texture)
patch = out / "texture.patch"
patch.write_text("".join(diff), newline="\n")
(out / "manifest.json").write_text(json.dumps({"patch": sha256(patch.read_bytes()).hexdigest(), "files": changed}, indent=2)+"\n")
