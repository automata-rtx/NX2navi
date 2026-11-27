"""Layer actual memory provenance and native-only write/read state on the rebased placement constructor."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent


def once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Expected one stable physical resource anchor: {old[:120]}")
    return source.replace(old, new, 1)


def registry_header(source):
    anchor = 'int rc_registry_placed_image_written(RcRegistry *, RcRegistryImageBinding, RcInterval placement,'
    return once(source, anchor, '''typedef struct {
    uint64_t identity, offset, bytes;
} RcRegistryImageMemory;
int rc_registry_image_memory(RcRegistry *, RcRegistryImageBinding, RcRegistryImageMemory);
int rc_registry_placed_image_version(RcRegistry *, RcRegistryImageBinding, uint64_t birth,
                                     RcRegistryPosition read, RcRegistryNativeAttachment *);
int rc_registry_placed_attachment_advance(RcRegistry *, RcRegistryImageBinding, uint64_t birth,
    RcRegistryPosition output, RcRegistryNativeRecording, RcRegistryPosition initialized);
int rc_registry_placed_image_read_current(RcRegistry *, RcRegistryImageBinding, RcInterval,
    RcRegistryPosition output, RcRegistryPosition established, RcRegistryPosition read, int queued_predecessor);
''' + anchor)


def registry(source):
    anchor = "    uint8_t native_projected, native_unordered, native_bound_whole, native_ordered_effect;"
    source = once(source, anchor, "    RcRegistryImageMemory image_memory;\n" + anchor)
    source = once(source, '''native_image_hold_exact(r, owner, binding.hold, binding.image, &placement) && !owner->native_projected &&
        (full_initialization || (!owner->native_conflict && !owner->native_unordered));''',
        '''native_image_hold_exact(r, owner, binding.hold, binding.image, &placement) && !owner->native_projected &&
        owner->image_memory.identity && (full_initialization || !owner->native_unordered);''')
    anchor = "static int native_projected_interval(RcInterval interval) {"
    return once(source, anchor, (HERE / "physical_registry.inc").read_text(encoding="utf-8").rstrip() + "\n\n" + anchor)


def plane(source):
    anchor = "int vk_native_plane_acquire(VkNativeImageHold *hold, const tex_t *original, const VkTexImage *image, VkImagePlane *out) {"
    source = once(source, anchor, '''static int native_plane_register_memory(const VkNativeImageHold *hold, RcRegistryWrite owner) {
    const VkNativePlacement *p = &hold->fact.placement;
    const uint64_t image = (uint64_t)(uintptr_t)hold->image;
    return rc_registry_image_memory(rc_registry_runtime(), (RcRegistryImageBinding){image, owner},
        (RcRegistryImageMemory){(uint64_t)(uintptr_t)p->memory, p->offset, p->size});
}

''' + anchor)
    anchor = """                hold->immutable_plane_recipe = *image;
                hold->plane_projection = p.ranges;"""
    source = once(source, anchor, """                hold->immutable_plane_recipe = *image;
                native_plane_register_memory(hold, owner);
                hold->plane_projection = p.ranges;""")
    anchor = '''            == RC_REGISTRY_OK;
        if (exact) {
            hold->plane = (VkImagePlane){.interval = interval, .owner = owner, .recipe = *image,'''
    source = once(source, anchor, '''            == RC_REGISTRY_OK;
        if (exact && !native_plane_register_memory(hold, owner)) {
            if (rc_registry_image_hold_release_extents(rc_registry_runtime(), &owner, 1, 0) != RC_REGISTRY_OK)
                rc_registry_fail_closed(rc_registry_runtime());
            exact = 0;
        }
        if (exact) {
            hold->plane = (VkImagePlane){.interval = interval, .owner = owner, .recipe = *image,''')
    anchor = "static void placed_unknown_write_locked(const VkNativeImageHold *writer) {"
    source = once(source, anchor, "static void placed_overlap_written(const VkNativeImageHold *writer, int include_self) {")
    source = once(source, "        if (!peer->plane.owner.id || !placed_overlap(actual, other)) continue;",
        "        if ((!include_self && peer == writer) || !peer->plane.owner.id || !placed_overlap(actual, other)) continue;")
    source = once(source, "        peer->plane.output = (RcRegistryPosition){0};",
                  "        peer->plane.output = (RcRegistryPosition){0};\n"
                  "        peer->plane.initialization = (RcRegistryNativeImageOrder){0};\n"
                  "        peer->placed_layout = (VkPlacedLayout){0};")
    anchor = "void vk_native_placed_unknown_write(VkImage image) {"
    source = once(source, anchor, '''static void placed_unknown_write_locked(const VkNativeImageHold *writer) {
    placed_overlap_written(writer, 1);
}

''' + anchor)
    source = once(source, '''    const int current = retained && rc_registry_native_image_read_current(registry, identity,
        &plane->interval, &plane->owner, 1, version->output, read);''',
        '''    const int current = retained && rc_registry_placed_image_read_current(registry, binding, plane->interval,
        version->output, hold->placed_layout.at.initialized, read, 0);''')
    anchor = "    // The registry tracks opaque backing hazards. None of this publishes a raw or alternate byte projection."
    source = once(source, anchor, "    placed_overlap_written(hold, 0);\n" + anchor)
    anchor = "    if (whole) plane->initialization = (RcRegistryNativeImageOrder){output, recording};"
    source = once(source, anchor, '''    if (whole) {
        plane->initialization = (RcRegistryNativeImageOrder){output, recording};
        hold->placed_layout = (VkPlacedLayout){.at = plane->initialization};
    }''')
    anchor = "void vk_native_plane_attachment_update(VkImage image, RcRegistryPosition output, RcRegistryNativeRecording recording) {"
    fragments = ["physical_transfer.inc", "physical_attachment.inc"]
    source = once(source, anchor, "\n\n".join((HERE / name).read_text(encoding="utf-8").rstrip() for name in fragments) + "\n\n" + anchor)
    anchor = "    if (hold->plane.batch == batch) {"
    return once(source, anchor, '''    if (hold->placed_layout.at.recording.part == batch) {
        if (handed) hold->placed_layout.completed = 1;
        else {
            hold->placed_layout = (VkPlacedLayout){0};
            hold->plane.initialization = (RcRegistryNativeImageOrder){0};
        }
    }
''' + anchor)


def plane_header(source):
    anchor = "int vk_native_placed_seed(const VkImagePlaneWrite *);"
    return once(source, anchor, anchor + '''
typedef struct {
    RcRegistryNativeImageOrder at;
    int completed;
} VkPlacedLayout;
int vk_native_placed_layout_current(VkNativeImageHold *, const VkTexImage *, VkPlacedLayout *);
int vk_native_placed_layout_issued(const VkImagePlaneWrite *);
int vk_native_placed_attachment_issued(const VkImagePlaneWrite *, VkPlacedLayout);
int vk_texture_placed_attachment_written(const tex_t *, const VkTexImage *, uint64_t fence);
int vk_texture_placed_discard(const tex_t *, const VkTexImage *, uint64_t fence);
int vk_native_plane_opaque_copy_issued(const VkImagePlaneWrite *);
int vk_native_placed_transfer_version(VkNativeImageHold *, const VkTexImage *, RcRegistryPosition,
                                      RcRegistryNativeAttachment *);
const VkTexImage *vk_native_placed_transfer_read(VkNativeImageHold *, const VkTexImage *, RcRegistryPosition,
    uint64_t version, int already_queued, VkImagePlane *);
const VkTexImage *vk_texture_placed_transfer_load(const tex_t *, const VkTexImage *, RcRegistryPosition, uint64_t fence,
    VkImagePlane *, RcRegistryNativeAttachment *, uint64_t *read_part);
''')


def uses(source):
    anchor = "void vk_texture_attachment_written(VkImage image, uint64_t fence, int retained) {"
    source = once(source, anchor, (HERE / "physical_transfer_use.inc").read_text(encoding="utf-8").rstrip() + "\n\n" + anchor)
    anchor = '''static int texture_placed_inline_clear_locked(Tex *e) {
    VkImagePlaneWrite written;
    return texture_placed_prepare_locked(&e->t, &e->pub, vk_exec_recording_fence(), 1, 0, &written) &&
        vk_native_placed_seed(&written);
}'''
    return once(source, anchor, '''static int texture_placed_inline_initialize_locked(Tex *e, int cleared) {
    VkImagePlaneWrite written;
    return texture_placed_prepare_locked(&e->t, &e->pub, vk_exec_recording_fence(), 1, 0, &written) &&
        (cleared ? vk_native_placed_seed(&written) : vk_native_placed_layout_issued(&written));
}

int vk_texture_placed_attachment_written(const tex_t *texture, const VkTexImage *image, uint64_t fence) {
    VkImagePlaneWrite directed;
    VkPlacedLayout layout;
    lock();
    int published = 0;
    if (texture_placed_prepare_locked(texture, image, fence, 1, 1, &directed) &&
        vk_native_placed_layout_current(directed.native, image, &layout)) {
        const int active = (layout.at.recording.part == directed.batch &&
                            layout.at.recording.command == vk_exec_recording_command());
        if (active || layout.completed || texture_placed_recording_handed(layout.at.recording.part, layout.at.initialized.scene, fence))
            published = vk_native_placed_attachment_issued(&directed, layout);
    }
    unlock();
    return published;
}

int vk_texture_placed_discard(const tex_t *texture, const VkTexImage *image, uint64_t fence) {
    VkImagePlaneWrite discarded;
    lock();
    const int recorded = texture_placed_prepare_locked(texture, image, fence, 1, 0, &discarded) &&
        vk_native_placed_layout_issued(&discarded);
    unlock();
    return recorded;
}''')


def custody(source):
    anchor = "    PoolRec *pool_placement;"
    return once(source, anchor, "    VkPlacedLayout placed_layout;\n" + anchor)


def texture(source):
    source = once(source, "static int texture_placed_inline_clear_locked(Tex *);",
        "static int texture_placed_inline_initialize_locked(Tex *, int cleared);")
    return once(source, '''    if (e->pub.bound && !((e->f.depth || e->f.stencil) &&
         (uint64_t)(uintptr_t)cb == vk_exec_recording_command() && texture_placed_inline_clear_locked(e)))''',
        '''    if (e->pub.bound && !((uint64_t)(uintptr_t)cb == vk_exec_recording_command() &&
         texture_placed_inline_initialize_locked(e, e->f.depth || e->f.stencil)))''')


def replay(source):
    anchor = "void vk_exec_targets_written(VkExec *ex, uint32_t native_mask, uint32_t actual_writes) {"
    source = once(source, anchor, "static int attachment_same_plane(const VkExecTarget *, const VkTexImage *);\n\n" + anchor)
    anchor = '''            if (!retained && target->img && target->img->bound)
                vk_native_placed_unknown_write((VkImage)(uintptr_t)t->binding.image);
            vk_texture_attachment_written((VkImage)(uintptr_t)t->binding.image, ex->fence, retained);'''
    source = once(source, anchor, '''            if (target->img && target->img->bound) {
                if (target->tex && attachment_same_plane(target, target->img) &&
                    vk_texture_placed_attachment_written(target->tex, target->img, ex->fence)) {
                    vk_texture_attachment_storage_written(target->image, target->img->addr);
                    continue;
                }
                vk_native_placed_unknown_write((VkImage)(uintptr_t)t->binding.image);
            }
            vk_texture_attachment_written((VkImage)(uintptr_t)t->binding.image, ex->fence, retained);''')
    anchor = '''        if (!vk_texture_plane_issued(&placed_clear[i], i == 8 ? OP_CLEAR_DS : OP_CLEAR_COLOR))
            vk_native_placed_unknown_write(target->image);'''
    return once(source, anchor, '''        if (!vk_texture_plane_issued(&placed_clear[i], i == 8 ? OP_CLEAR_DS : OP_CLEAR_COLOR) &&
            !(attachment->loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE && target->tex &&
                attachment_same_plane(target, target->img) &&
                vk_texture_placed_discard(target->tex, target->img, ex->fence)))
            vk_native_placed_unknown_write(target->image);''')


def xfer(source):
    source = once(source, "    uint64_t physical_version;", "    uint64_t physical_version;\n    int previous_graphics_part, defined;")
    source = once(source, "        retained.projected = 1;", "        retained.projected = retained.defined = 1;")
    source = once(source, '''    retained.image = vk_texture_attachment_load(p->src, s->img, read, fence,
                                                 &retained.plane, &version, &read_part);''', '''    retained.image = s->img->bound ?
        vk_texture_placed_transfer_load(p->src, s->img, read, fence, &retained.plane, &version, &read_part) :
        vk_texture_attachment_load(p->src, s->img, read, fence, &retained.plane, &version, &read_part);''')
    source = once(source, "        retained.physical_version = version.version;",
        "        retained.physical_version = version.version;\n"
        "        retained.defined = rc_registry_position_valid(version.initialized);\n"
        "        retained.previous_graphics_part = s->img->bound && version.recording.part != read_part;")
    anchor = "        VkImage input = output.native ? retained.image->image : s.img->image;"
    source = once(source, anchor, '''        if (output.native && retained.previous_graphics_part) {
            // An earlier already handed graphics command can still be in flight. The queue-ordered
            // memory dependency makes both attachment writes and any ordered alias writes available.
            const VkMemoryBarrier2 memory = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
            const VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .memoryBarrierCount = 1, .pMemoryBarriers = &memory};
            vkCmdPipelineBarrier2(ex->cb, &dependency);
            ex->recorded++;
        }
''' + anchor)
    anchor = '''    int owned = output.native && (projected ? vk_texture_plane_issued(&output, OP_COPY_T2T) :
                                                       vk_native_plane_copy_issued(&output));'''
    source = once(source, anchor, '''    int owned = output.native && (!retained.defined ? vk_native_plane_opaque_copy_issued(&output) :
        projected ? vk_texture_plane_issued(&output, OP_COPY_T2T) : vk_native_plane_copy_issued(&output));''')
    source = once(source, '"sx=%d sy=%d dx=%d dy=%d w=%u h=%u full=%d",',
        '"sx=%d sy=%d dx=%d dy=%d w=%u h=%u full=%d definedness=%s synchronization=%s",')
    return once(source, 's->x, s->y, d->x, d->y, d->w, d->h, !dest->preserves);',
        's->x, s->y, d->x, d->y, d->w, d->h, !dest->preserves, source->defined ? "known" : "opaque",\n'
        '           source->previous_graphics_part ? "earlier-graphics-part" : "active-or-published");')


def compose(base, out):
    proof = json.loads((base / "composition-manifest.json").read_bytes())
    changes = {"resource_core_registry.c": registry, "resource_core_registry.h": registry_header,
               "vk_native_image_plane_memory.inc": plane, "vk_native_image_plane.h": plane_header,
               "vk_texture_uses.h": uses, "vk_exec_xfer.c": xfer, "vk_texture.c": texture, "vk_exec.c": replay,
               "vk_native_custody_memory.inc": custody}
    for member, value in proof["files"].items():
        raw = (base / member).read_bytes()
        assert sha256(raw).hexdigest() == value["sha256"]
        transform = changes.pop(Path(member).name, None)
        if transform:
            value["placement_source_before_frontier"] = value["sha256"]
            raw = transform(raw.decode().replace("\r\n", "\n")).encode()
            value["sha256"] = sha256(raw).hexdigest()
        path = out / member
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(raw)
    assert not changes, sorted(changes)
    proof["qualifications"] = "Exact physically disjoint image writers no longer occlude a distinct bound native read. Unknown and raw overlap guards remain active."
    (out / "composition-manifest.json").write_text(json.dumps(proof, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    assert args.base.resolve(strict=True).parent == HERE and args.output.resolve().parent == HERE
    compose(args.base, args.output)
