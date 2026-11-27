from difflib import unified_diff
from hashlib import sha256
import json
from pathlib import Path
from subprocess import run

root = Path.cwd()
out = root / "build/private-present-writer-version"
test = root / "tests/present_source_check.py"
before = test.read_text(encoding="utf-8")
source = before

def replace(old, new):
    global source
    assert source.count(old) == 1, old
    source = source.replace(old, new)

replace("""    MemBackingCapture *image_host_backing;
    int pin_owned""","""    MemBackingCapture *image_host_backing;
    RcInterval *image_device_intervals, *image_private_mapping;
    uint32_t image_device_count, image_private_mapping_count, n_up;
    uint64_t image_device_size, content_revision;
    RcRegistryPosition native_write;
    int pin_owned""")
replace("""    int pin_owned, pin_detached, bound_to, source_canonical, source_blocked;""","""    VmaAllocation bound_to;
    int pin_owned, pin_detached, source_canonical, source_blocked;""")
replace("""int mem_backing_current(const MemBackingCapture *backing) { (void)backing; return 1; }""","""static int mapping_current = 1;
int mem_backing_current(const MemBackingCapture *backing) { assert(backing); return mapping_current; }
static int image_alias_guest_mapping_current(uint64_t address, uint64_t bytes, const RcInterval *expected, uint32_t count) {
    assert(tex_lock);
    return mapping_current && expected && count == 1 && expected->address == address && expected->range.size == bytes;
}""")
replace("""RcRegistryPosition vk_exec_resource_position(void) { return (RcRegistryPosition){0}; }""","""static RcRegistryPosition producer_position;
RcRegistryPosition vk_exec_resource_position(void) { return producer_position; }""")
replace("""''' + section(uses, 'enum { TEXTURE_USE_BUCKETS', 'static TextureUseNode *texture_use_find') + functions(
        uses, 'texture_use_retain_instance', 'texture_use_unlink'
    )""","""''' + section(uses, 'enum { TEXTURE_USE_BUCKETS', 'static TextureUseNode *texture_use_find') + functions(
        uses, 'texture_use_retain_instance', 'texture_use_unlink'
    )""") if False else None

replace("""    ) + functions(content, 'content_defer_instance_mode', 'content_defer_instance') + section(
        tex, 'static Tex *texture_get_locked(', 'void vk_texture_present_release('
    ) + functions(tex, 'vk_texture_present_release', 'vk_texture_present_retain_alias_image') + '\\n' + r'''""","""    ) + functions(content, 'content_defer_instance_mode', 'content_defer_instance') + r'''
static void texture_use_nodes_cancel(TextureUseNode *head) { assert(!head); }
static void texture_native_uses_free(TextureNativeUse **head) { assert(!*head); }
''' + functions(
        uses, 'texture_use_active', 'texture_use_active_remove', 'texture_writer_handoff_release',
        'texture_use_batch_free', 'vk_texture_uses_seal', 'vk_texture_uses_handed',
        'vk_texture_uses_abandon', 'vk_texture_uses_cancel'
    ) + section(
        tex, 'static Tex *texture_get_locked(', 'void vk_texture_present_release('
    ) + functions(tex, 'vk_texture_present_release', 'vk_texture_present_retain_alias_image',
                   'present_retain_writer', 'vk_texture_pinned_write_matches_locked',
                   'vk_texture_present_retain_pinned_image', 'render_target_written',
                   'vk_texture_render_target_written_present') + '\\n' + r'''""")
replace("""static void texture_use_nodes_cancel(TextureUseNode *head) { assert(!head); }""","""static void gpu_written_prepared(Tex *entry) {
    assert(tex_lock && producer_position.scene && entry->pub.image);
    entry->native_write = producer_position;
    entry->pub.gpu_owned = 1;
    entry->content_revision++;
}
static void vk_dlaa_hud_write(VkImage image) { assert(tex_lock && image); }
static int image_alias_placement_current(const Tex *entry) { (void)entry; abort(); }
static void bound_alias_whole_written(Tex *entry, RcRegistryPosition output) { (void)entry; (void)output; abort(); }
static int image_alias_note_written(Tex *entry, const void *written, unsigned count, RcRegistryPosition output) {
    (void)entry; (void)written; (void)count; (void)output; abort();
}
static void texture_use_nodes_cancel(TextureUseNode *head) { assert(!head); }""")
replace("""    VkTexImage image;
    VmaAllocation allocation;
    VkMemoryImageHold *target_hold;""","""    union { VkTexImage image, result; };
    const tex_t *receiver;
    RcInterval *demands;
    uint32_t demand_count;
    VmaAllocation allocation;
    VkMemoryImageHold *target_hold;""")
replace("""    RcInterval *image_device_intervals, *image_private_mapping;
    uint32_t image_device_count, image_private_mapping_count, n_up;""","""    RcInterval *image_device_intervals, *image_private_mapping, *alias_full_demand;
    uint32_t image_device_count, image_private_mapping_count, n_up, alias_full_count;""")
replace("""int main(void) {
    (void)pins_live;""",r"""static void writer_version(void) {
    Tex owner = image(701, 702, 0x7000);
    owner.t = guest;
    owner.t.L.size = 256;
    owner.pub.levels = owner.pub.layers = owner.pub.samples = 1;
    const VkImage exact = owner.pub.image;
    RcInterval mapping = {.address = owner.pub.addr, .mapping = 5, .range = {7, 16, owner.t.L.size}};
    owner.image_private_mapping = &mapping;
    owner.image_private_mapping_count = 1;
    current = &owner;
    nvn_hm_put(&by_addr, &owner.pub.addr, &owner);
    VkTexturePresentSource *out = NULL;
    VkTexturePresentVersion original, selected;
    VkTexturePresentSource *unwritten = capture(&guest, exact);
    assert(!vk_texture_present_writer_version(unwritten, exact, &selected));
    vk_texture_present_release(unwritten);

    producer_position = (RcRegistryPosition){51, 2};
    assert(vk_texture_render_target_written_present(exact, owner.pub.addr, 0, NULL, &out) == 1);
    assert(out && out->raw && out->raw->image == exact && !vk_texture_present_writer_handed(out));
    assert(vk_texture_present_writer_version(out, exact, &original));
    assert(!vk_texture_present_writer_version(out, HANDLE(VkImage, 703), &selected));
    assert(original.writer.scene == 51 && original.writer.ordinal == 3 && original.revision == 1 &&
           original.address == owner.pub.addr && original.bytes == 256 && original.serial == owner.t.serial);

    VkTexturePresentSource *same = capture(&guest, exact);
    assert(vk_texture_present_writer_version(same, exact, &selected));
    assert(selected.revision == original.revision && selected.writer.ordinal == original.writer.ordinal);
    TextureUseBatch *first = vk_texture_uses_seal(51, 0);
    assert(first && !vk_texture_present_writer_handed(out));
    vk_texture_uses_handed(first);
    assert(vk_texture_present_writer_handed(out));
    texture_uses.sealed_head = texture_uses.sealed_tail = NULL;
    texture_use_batch_free(first);
    assert(vk_texture_present_writer_handed(out)); // still owned independently after actual batch retirement

    // The same physical image has a later actual partial write. It changes the version even though identity and shape do not.
    VkTexturePresentSource *later = NULL;
    producer_position = (RcRegistryPosition){52, 4};
    assert(vk_texture_render_target_written_present(exact, owner.pub.addr, 0, NULL, &later) == 1);
    assert(later && later->raw == out->raw && !vk_texture_present_writer_handed(later));
    VkTexturePresentSource *overwritten = capture(&guest, exact);
    assert(vk_texture_present_writer_version(overwritten, exact, &selected));
    assert(selected.revision == original.revision + 1 && selected.writer.ordinal == 5);
    owner.n_up++;
    VkTexturePresentSource *uploaded = capture(&guest, exact);
    assert(vk_texture_present_writer_version(uploaded, exact, &selected) && selected.uploads == original.uploads + 1);
    owner.pub.format = VK_FORMAT_R8G8B8A8_SRGB;
    VkTexturePresentSource *reshaped = capture(&guest, exact);
    assert(vk_texture_present_writer_version(reshaped, exact, &selected) && selected.format != original.format);
    owner.pub.format = original.format;

    mapping_current = 0;
    VkTexturePresentSource *remapped = capture(&guest, exact);
    assert(remapped && !vk_texture_present_writer_version(remapped, exact, &selected)); // normal present behavior stays intact
    lock();
    assert(!present_retain_writer(&owner, exact));
    unlock();
    mapping_current = 1;
    vk_texture_uses_cancel(52);
    assert(!vk_texture_present_writer_handed(later) && vk_texture_present_writer_handed(out));

    // A second native part of an already-handed guest scene has its own queue fate.
    producer_position = (RcRegistryPosition){51, 8};
    VkTexturePresentSource *uncertain = NULL;
    assert(vk_texture_render_target_written_present(exact, owner.pub.addr, 0, NULL, &uncertain) == 1);
    TextureUseBatch *failed = vk_texture_uses_seal(51, 0);
    vk_texture_uses_abandon(failed);
    assert(!vk_texture_present_writer_handed(uncertain));
    texture_uses.sealed_head = texture_uses.sealed_tail = NULL;
    texture_use_batch_free(failed);
    assert(!vk_texture_present_writer_handed(uncertain));

    vk_texture_present_release(uncertain);
    vk_texture_present_release(remapped);
    vk_texture_present_release(reshaped);
    vk_texture_present_release(uploaded);
    vk_texture_present_release(overwritten);
    vk_texture_present_release(later);
    vk_texture_present_release(same);
    vk_texture_present_release(out);
    assert(!texture_uses.batches && !image_holds.n);
    producer_position = (RcRegistryPosition){0};
    nvn_hm_del(&by_addr, &owner.pub.addr);
}

int main(void) {
    (void)pins_live;""")
replace("""    reclaim_completed();
    assert(!image_holds.n""","""    reclaim_completed();
    writer_version();
    assert(!image_holds.n""")
replace("""puts("Present source: exact material, pin, raw alias, depth, HDR fallback and physical retirement passed");""","""puts("Present source: exact writers, cancellation, remap, later content, pin, HDR fallback and physical retirement passed");""")
replace("""uint64_t vk_exec_recording_fence(void) { return 0; }""",
        """uint64_t vk_exec_recording_fence(void) { return producer_position.scene; }""")
replace("""    owner.bound_to = 1;""", """    owner.bound_to = HANDLE(VmaAllocation, 201);""")
replace("""    ) + section(
        tex, 'static Tex *texture_get_locked(', 'void vk_texture_present_release('
    ) + functions(tex, 'vk_texture_present_release', 'vk_texture_present_retain_alias_image',""",
"""    ) + function(tex, 'texture_get_locked') + section(
        tex, 'struct VkTexturePresentSource {', 'static int texture_history_sample_locked('
    ) + functions(tex, 'present_source_retain', 'vk_texture_present_retain_image',
                   'vk_texture_present_retain_held_image', 'vk_texture_present_capture',
                   'vk_texture_present_release', 'vk_texture_present_retain_alias_image',""")
replace("""        'vk_mem_image_hold_retain_exact', 'vk_mem_image_release',""",
        """        'vk_mem_image_alias_current', 'vk_mem_image_hold_retain_exact', 'vk_mem_image_release',""")
replace("""    assert(!texture_uses.batches && !image_holds.n);
    producer_position = (RcRegistryPosition){0};
    nvn_hm_del(&by_addr, &owner.pub.addr);""","""    assert(!texture_uses.batches && !image_holds.n);
    nvn_hm_del(&by_addr, &owner.pub.addr);

    pin_t pin = {.t = guest};
    owner.pin_owned = 1;
    nvn_hm_put(&pins, &guest.serial, &pin);
    assert(nvn_texture_pin_attach(&pin.t, &owner, drop_pin_owner));
    VkPinnedTextureWrite attachment = {&pin.t, exact};
    assert(!vk_texture_present_retain_pinned_image(&attachment, HANDLE(VkImage, 703)) && !pin.refs);
    VkTexturePresentSource *pinned = vk_texture_present_retain_pinned_image(&attachment, exact);
    assert(pinned && pinned->pin == &pin.t && pin.refs == 1);
    assert(vk_texture_present_writer_version(pinned, exact, &selected) && selected.writer.ordinal == 9);
    owner.pin_detached = 1;
    assert(!vk_texture_present_retain_pinned_image(&attachment, exact) && pin.refs == 1);
    vk_texture_uses_cancel(51);
    assert(!vk_texture_present_writer_handed(pinned));
    vk_texture_present_release(pinned);
    assert(!pin.refs && !texture_uses.batches && !image_holds.n);
    nvn_hm_del(&pins, &guest.serial);
    producer_position = (RcRegistryPosition){0};""")
replace("""    VkTexturePresentSource *unwritten = capture(&guest, exact);""","""    VkTexturePresentSource *unwritten = capture(&guest, exact);""") if False else None
replace("""    assert(!pin.refs && !texture_uses.batches && !image_holds.n);
    nvn_hm_del(&pins, &guest.serial);""","""    assert(!pin.refs && !texture_uses.batches && !image_holds.n);
    nvn_hm_del(&pins, &guest.serial);

    owner.pin_detached = owner.pin_owned = 0;
    nvn_hm_put(&by_addr, &owner.pub.addr, &owner);
    texture_uses.batches = TEXTURE_BATCH_LIMIT;
    producer_position = (RcRegistryPosition){54, 2};
    VkTexturePresentSource *no_proof = NULL;
    assert(vk_texture_render_target_written_present(exact, owner.pub.addr, 0, NULL, &no_proof) == 1);
    assert(!no_proof && owner.native_write.scene == 54 && !image_holds.n);
    texture_uses.batches = 0;
    nvn_hm_del(&by_addr, &owner.pub.addr);""")
dst = out / "edited/tests/present_source_check.py"
dst.parent.mkdir(parents=True, exist_ok=True)
dst.write_text(source, encoding="utf-8", newline="\n")
binding = root / "tests/binding_manifest_check.py"
binding_before = binding.read_text(encoding="utf-8")
anchor = "typedef struct VkTexturePresentSource VkTexturePresentSource;"
assert binding_before.count(anchor) == 1
binding_source = binding_before.replace(anchor, anchor +
    "\n/* This consumer records selected image use, without presentation content evidence. */" +
    "\ntypedef struct { uint64_t unused; } VkTexturePresentVersion;")
(out / "edited/tests/binding_manifest_check.py").write_text(binding_source, encoding="utf-8", newline="\n")
patch = out / "tests.patch"
patch.write_text("".join(unified_diff(before.splitlines(True), source.splitlines(True), fromfile="a/tests/present_source_check.py", tofile="b/tests/present_source_check.py")) +
                 "".join(unified_diff(binding_before.splitlines(True), binding_source.splitlines(True),
                                      fromfile="a/tests/binding_manifest_check.py", tofile="b/tests/binding_manifest_check.py")), newline="\n")
print(sha256(patch.read_bytes()).hexdigest())
