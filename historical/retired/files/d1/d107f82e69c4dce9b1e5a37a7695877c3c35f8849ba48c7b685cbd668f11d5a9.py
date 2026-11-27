from difflib import unified_diff
from pathlib import Path
stage=Path('build/private-clear-texture-projection')
diff=[]
def edit(name,pairs):
    p=Path(name); original=p.read_bytes().decode()
    raw=original.replace('\r\n','\n')
    source=raw
    for a,b in pairs:
        assert raw.count(a)==1,(name,a[:125],raw.count(a))
        raw=raw.replace(a,b,1)
    assert raw!=source
    final=raw.replace('\n','\r\n') if '\r\n' in original else raw
    (stage/'edit'/p).write_bytes(final.encode())
    diff.extend(unified_diff(original.splitlines(True),final.splitlines(True),f'a/{name}',f'b/{name}'))

edit('runtime/vk.h',[
('''void vk_texture_alias_transfer_written(const tex_t *, VkImage, const view_t *, const NVNcopyRegion *);
''','''void vk_texture_alias_transfer_written(const tex_t *, VkImage, const view_t *, const NVNcopyRegion *);
void vk_texture_alias_clear_written(const tex_t *, VkImage, const VkImageSubresourceRange *);
'''),
('''void vk_texture_write_target_written(VkTextureWriteTarget *);
''','''void vk_texture_write_target_written(VkTextureWriteTarget *);
void vk_texture_write_target_clear_written(VkTextureWriteTarget *, const VkImageSubresourceRange *);
'''),
])
edit('runtime/vk_exec_xfer.c',[
('''int vk_exec_clear_alias_candidate(const p_clear_tex *p) {
    if (!vk_texture_alias_region_transfer(p->tex, p->has_view ? &p->view : NULL, &p->r) ||''','''int vk_exec_clear_alias_candidate(const p_clear_tex *p) {
    if (!p->tex) return 0;
    view_t view = p->view;
    if (view.set_format && view.format == p->tex->d.format) view.set_format = 0;
    if (!vk_texture_alias_region_transfer(p->tex, p->has_view ? &view : NULL, &p->r) ||'''),
('''    vk_texture_write_target_written(clear->target);
    clear->target = NULL;
''','''    vk_texture_write_target_clear_written(clear->target, &clear->range);
    clear->target = NULL;
'''),
('''    if (img->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
        const NVNcopyRegion actual = {s.x, s.y, s.z, (int)s.w, (int)s.h, (int)s.nz};
        vk_texture_alias_transfer_written(t, img->image, p->has_view ? &p->view : NULL, &actual);
    }
}

// ---- parallel groups''','''    vk_texture_alias_clear_written(t, img->image, &clear.range);
}

// ---- parallel groups'''),
])
edit('runtime/vk_texture_alias_bytes.h',[
('''static int texture_alias_view_covered(VkImageSubresourceRange range,''','''// Like a sampled view, an issued clear names complete planes. Validate the literal native subresource range
// before translating it to the shared selector; clipping an invalid range would grant unwritten bytes.
static int texture_alias_clear_planes(VkImageSubresourceRange range, const VkTexImage *image,
                                      VkTextureAliasLayout *layout) {
    if (range.aspectMask != image->aspect || !range.levelCount || !range.layerCount ||
        range.baseMipLevel >= image->levels || range.levelCount > image->levels - range.baseMipLevel ||
        range.baseArrayLayer >= image->layers || range.layerCount > image->layers - range.baseArrayLayer) return 0;
    const view_t view = {.set_levels = 1, .base_level = range.baseMipLevel, .nlevels = range.levelCount,
                         .set_layers = 1, .min_layer = range.baseArrayLayer, .nlayers = range.layerCount};
    return texture_alias_selected_planes(&view, image, layout);
}

static int texture_alias_view_covered(VkImageSubresourceRange range,'''),
])
edit('runtime/vk_texture.c',[
('''void vk_texture_write_target_written(VkTextureWriteTarget *target) {
    lock();
    write_target_recorded(target);
    nvn_texture_pin_release(target->pin);
    unlock();
    vk_texture_restore_cancel(target->seed);
    free(target);
}
''','''static void image_alias_clear_written_locked(Tex *, const VkImageSubresourceRange *);

static void write_target_finish(VkTextureWriteTarget *target, const VkImageSubresourceRange *clear) {
    lock();
    write_target_recorded(target);
    if (clear) image_alias_clear_written_locked(target->entry, clear);
    nvn_texture_pin_release(target->pin);
    unlock();
    vk_texture_restore_cancel(target->seed);
    free(target);
}

void vk_texture_write_target_written(VkTextureWriteTarget *target) {
    write_target_finish(target, NULL);
}

void vk_texture_write_target_clear_written(VkTextureWriteTarget *target, const VkImageSubresourceRange *range) {
    write_target_finish(target, range);
}
'''),
('''static int image_alias_note_written(Tex *e, const NVNcopyRegion *box,''','''static void image_alias_note_private_projection(Tex *e, const RcInterval *covered, uint32_t count, int whole) {
    __atomic_fetch_add(&alias_native_producers, 1, __ATOMIC_RELAXED);
    if (!e->alias_fragment_owner) {
        if (nvn_hm_put(&alias_fragment_owners, &e->pub.image, e))
            rt_fatal("vk: duplicate native image fragment owner");
        e->alias_fragment_owner = 1;
    }
    if (whole && !e->alias_full_demand) {
        e->alias_full_demand = malloc(count * sizeof *e->alias_full_demand);
        if (e->alias_full_demand) {
            memcpy(e->alias_full_demand, covered, count * sizeof *covered);
            e->alias_full_count = count;
        }
    }
}

static int image_alias_note_written(Tex *e, const NVNcopyRegion *box,'''),
('''    if (result) __atomic_fetch_add(&alias_native_producers, 1, __ATOMIC_RELAXED);
    if (result && !e->alias_fragment_owner) {
        if (nvn_hm_put(&alias_fragment_owners, &e->pub.image, e))
            rt_fatal("vk: duplicate native image fragment owner");
        e->alias_fragment_owner = 1;
    }
    if (result && whole && !e->alias_full_demand) {
        e->alias_full_demand = malloc(count * sizeof *e->alias_full_demand);
        if (e->alias_full_demand) {
            memcpy(e->alias_full_demand, covered, count * sizeof *covered);
            e->alias_full_count = count;
        }
    }
''','''    if (result) image_alias_note_private_projection(e, covered, count, whole);
'''),
('''static void image_alias_region_written(const tex_t *t, VkImage image,''','''static int image_alias_placement_current(const Tex *);

static void image_alias_clear_written_locked(Tex *e, const VkImageSubresourceRange *range) {
    if (!e || !range || e->pub.type != VK_IMAGE_TYPE_2D || !nvn_gpu_only(e->pub.addr)) return;
    RcRegistryPosition output = vk_exec_resource_position();
    if (!rc_registry_position_valid(output)) return;
    output.ordinal |= 1;
    const int whole = !range->baseMipLevel && range->levelCount == e->pub.levels &&
        !range->baseArrayLayer && range->layerCount == e->pub.layers;
    VkTextureAliasLayout layout;
    if (!image_alias_exact_layout(e, &layout) || !texture_alias_clear_planes(*range, &e->pub, &layout)) return;
    if (e->bound_to) {
        // Bound snapshots require a whole-image receipt and current native binding. That receipt covers
        // meaningful planes only. A partial clear must not revive the whole physical image.
        if (whole && e->image_device_count && vk_mem_image_alias_current(e->pub.image, e->pub.addr,
                e->image_device_size, e->bound_to, e->image_device_intervals, e->image_device_count)) {
            bound_alias_forget(e);
            bound_alias_whole_written(e, output);
        }
        return;
    }
    const uint32_t maps = e->image_private_mapping_count;
    if (!maps || maps != e->image_mapped_hold_count || !image_alias_placement_current(e)) return;
    RcInterval *demands = NULL;
    const RcInterval *covered = whole ? e->alias_full_demand : NULL;
    uint32_t count = covered ? e->alias_full_count : 0;
    if (!covered) {
        demands = malloc(IMAGE_ALIAS_MAX_WRITE_FRAGMENTS * sizeof *demands);
        if (demands && texture_alias_demand(&e->t.d, &layout, e->image_private_mapping, maps,
                e->pub.addr, e->t.L.size, demands, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &count)) covered = demands;
    }
    if (count && covered &&
        image_alias_project_write(e, e->image_private_mapping, maps, covered, count, output, 0))
        image_alias_note_private_projection(e, covered, count, whole);
    free(demands);
}

void vk_texture_alias_clear_written(const tex_t *t, VkImage image, const VkImageSubresourceRange *range) {
    if (!t || !image || !nvn_gpu_only((uintptr_t)t->mem)) return;
    lock();
    Tex *e = nvn_texture_pin_attachment(t);
    if (!e) {
        TexKey key;
        make_key(t, &key);
        e = nvn_hm_get(&by_key, &key);
    }
    if (e && e->t.serial == t->serial && e->pub.image == image) image_alias_clear_written_locked(e, range);
    unlock();
}

static void image_alias_region_written(const tex_t *t, VkImage image,'''),
])
edit('tests/resource_core_native_image_check.c',[
('''int main(void) {
    padded_bound_writer_leaves_older_independent_bytes_current();''','''static void clear_and_copy_keep_their_exact_same_image_planes(void) {
    for (int clear_proved = 0; clear_proved <= 1; ++clear_proved) {
        RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 16, 4});
        assert(r);
        const RcInterval place = interval(9, 0, 512, 0x1000, 17);
        const RcInterval read = interval(9, 64, 96, 0x5000, 18);
        const RcInterval hole = interval(9, 160, 32, 0x5060, 18);
        const RcInterval defined_prior = interval(9, 192, 32, 0x5080, 18);
        const RcRegistryImageWriteExtent older = hold(r, 100, defined_prior), selected = hold(r, 200, place);
        const RcRegistryWrite older_effect = declare_image(r, defined_prior, at(3)),
            clear = declare_image(r, place, at(5)), copy = declare_image(r, place, at(7));
        const RcSourceRange clear_plane = {9, 0, 160}, copied = {9, 64, 32};
        OK(rc_registry_declare_through(r, at(16)));
        publish(r, 100, older, &defined_prior.range, 1, at(3));
        record(r, older_effect, 100, older, at(3));
        const RcRegistryImageBinding binding = {200, selected.hold};
        assert(rc_registry_image_hold_recorded(r, clear, binding, at(5), 1));
        if (clear_proved) publish(r, 200, selected, &clear_plane, 1, at(5));
        record(r, clear, 200, selected, at(5));
        publish(r, 200, selected, &copied, 1, at(7));
        record(r, copy, 200, selected, at(7));
        OK(rc_registry_handoff_through(r, at(8)));
        rc_registry_image_producer_native_completed(r, clear, at(5), binding);
        OK(rc_registry_write_cancel(r, older_effect));
        OK(rc_registry_write_cancel(r, clear));
        OK(rc_registry_write_cancel(r, copy));
        RcRegistryNativeImageFailure failure;
        RcRegistryNativeImageFragment fragments[4];
        uint32_t count;
        RcRegistryResult got = rc_registry_native_image_snapshot_fragments(r, &read, 1, at(10), fragments, 4, &count, &failure);
        if (clear_proved) {
            assert(got == RC_REGISTRY_OK && count == 2);
            expect_fragment(fragments[0], 0, 200, selected.hold, interval(9, 64, 32, 0x1040, 17), at(7));
            expect_fragment(fragments[1], 0, 200, selected.hold, interval(9, 96, 64, 0x1060, 17), at(5));
            OK(rc_registry_native_image_snapshot_fragments(r, &defined_prior, 1, at(10), fragments, 4, &count, &failure));
            expect_fragment(fragments[0], 0, 100, older.hold, defined_prior, at(3));
        } else {
            assert(got == RC_REGISTRY_BLOCKED && !count && failure.gate == RC_NATIVE_IMAGE_READ_NO_PRODUCER &&
                failure.cause == RC_NATIVE_IMAGE_BLOCK_UNPROJECTED && failure.blocking_output.ordinal == 5);
        }
        assert(rc_registry_native_image_snapshot_fragments(r, &hole, 1, at(10), fragments, 4, &count, &failure) ==
            RC_REGISTRY_BLOCKED && !count && failure.gate == RC_NATIVE_IMAGE_READ_NO_PRODUCER);
        rc_registry_destroy(r);
    }
}

int main(void) {
    clear_and_copy_keep_their_exact_same_image_planes();
    padded_bound_writer_leaves_older_independent_bytes_current();'''),
])
edit('tests/ordered_image_writer_check.py',[
('''    clear.c.u[0] = 0;
    assert(vk_exec_clear_alias_candidate(&clear));
    p_copy_t2t copy''','''    clear.c.u[0] = 0;
    assert(vk_exec_clear_alias_candidate(&clear));
    clear.has_view = clear.view.set_format = 1;
    clear.view.format = gpu.d.format;
    assert(vk_exec_clear_alias_candidate(&clear));
    clear.view.format = NVN_FORMAT_R8;
    assert(!vk_exec_clear_alias_candidate(&clear));
    clear.view.format = gpu.d.format;
    clear.view.set_levels = 1;
    clear.view.base_level = 1;
    assert(!vk_exec_clear_alias_candidate(&clear));
    p_copy_t2t copy'''),

('''    all_peers = section(header,''','''    plane_layout = (root / 'vk_texture_alias_bytes.h').read_text()
    clear_planes = section(plane_layout, 'enum { VK_TEXTURE_ALIAS_MAX_PLANES', '#define VK_TEXTURE_ALIAS_MAX_BYTES')
    clear_planes += section(plane_layout, 'typedef struct {\\n    VkBufferImageCopy copy;', '// Every plane in the host stage')
    clear_planes += functions(plane_layout, 'texture_alias_selected_planes', 'texture_alias_clear_planes')
    all_peers = section(header,'''),
('''+ functions(tex, 'vk_texture_alias_region_transfer')''','''+ clear_planes + functions(tex, 'vk_texture_alias_region_transfer')'''),
('''    p_copy_t2t copy = {.src=&cpu,.dst=&gpu,.sr=full,.dr=full};''','''    VkTexImage array = {.levels = 2, .layers = 2, .aspect = VK_IMAGE_ASPECT_COLOR_BIT};
    VkTextureAliasLayout planes = {.count = 4, .bytes = 64, .planes = {
        {{.bufferOffset = 0, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}},1,16,1},
        {{.bufferOffset = 16, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,1}},1,16,1},
        {{.bufferOffset = 32, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,1,0,1}},1,16,1},
        {{.bufferOffset = 48, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,1,1,1}},1,16,1}}};
    assert(!texture_alias_clear_planes((VkImageSubresourceRange){VK_IMAGE_ASPECT_DEPTH_BIT,1,1,1,1}, &array, &planes));
    assert(!texture_alias_clear_planes((VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT,1,2,1,1}, &array, &planes));
    assert(texture_alias_clear_planes((VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT,1,1,0,1}, &array, &planes));
    assert(planes.count == 1 && planes.bytes == 48 && planes.planes[0].copy.bufferOffset == 32);
    p_copy_t2t copy = {.src=&cpu,.dst=&gpu,.sr=full,.dr=full};'''),
('''    source = function(xfer, 'copy_t2t')''','''    source = function(xfer, 'vk_exec_clear_commit')
    assert source.index('vkCmdClearColorImage') < source.index('vk_texture_write_target_clear_written')
    source = function(xfer, 'clear_tex')
    assert source.index('vkCmdClearColorImage') < source.index('vk_texture_alias_clear_written')
    assert source.index('vkCmdClearDepthStencilImage') < source.index('vk_texture_alias_clear_written')
    assert source.index('vk_texture_gpu_written') < source.index('vk_texture_alias_clear_written')
    source = function(tex, 'write_target_finish')
    assert source.index('write_target_recorded') < source.index('image_alias_clear_written_locked')
    assert source.index('image_alias_clear_written_locked') < source.index('nvn_texture_pin_release')
    source = function(xfer, 'copy_t2t')'''),
])
(stage/'clear-projection.patch').write_bytes(''.join(diff).encode())