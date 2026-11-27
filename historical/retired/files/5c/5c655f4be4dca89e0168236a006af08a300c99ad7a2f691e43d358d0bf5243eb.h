// Convert an owned array one staging range at a time. Uploads publish only after every demanded mip and layer
// has been written, including layers copied from the exact previous image.
enum { MATERIAL_LAYER_REGIONS = 256 };
#define MATERIAL_LAYER_STAGING (UINT64_C(8) << 20)

typedef struct {
    VkAstcRegion region;
    uint64_t offset, bytes;
    uint32_t row_bytes;
} TextureLayerMip;

static int texture_layer_mips(const Tex *e, const tex_t *recipe, TextureLayerMip *mips) {
    const nvn_texdesc *d = &recipe->d;
    uint32_t bw = e->f.astc_bw, bh = e->f.astc_bh;
    int tiled = cfg_bool("NX2NAVI_ASTC_GPU_DESWIZZLE");
    for (uint32_t level = 0; level < e->pub.levels; level++) {
        unsigned th, td, next_h, next_d;
        uint64_t offset = nvn_tex_level_geometry(d, &recipe->L, level, &th, &td);
        uint64_t end = level + 1 == e->pub.levels ? recipe->L.layer_size :
            nvn_tex_level_geometry(d, &recipe->L, level + 1, &next_h, &next_d);
        if (th > 5 || td > 5 || offset >= end || end > recipe->L.layer_size || (offset & 15)) return 0;
        VkAstcRegion region = {.w = mip(d->width, level), .h = mip(d->height, level), .slices = 1,
            .level = level, .bl = (uint8_t)tiled, .th = (uint8_t)th, .td = (uint8_t)td};
        VkAstcRegion block_linear = region;
        block_linear.bl = 1;
        if (vk_astc_region_bytes(&block_linear, bw, bh) > end - offset) return 0;
        mips[level] = (TextureLayerMip){.region = region, .offset = offset,
            .bytes = vk_astc_region_bytes(&region, bw, bh),
            .row_bytes = (region.w + bw - 1) / bw * 16};
    }
    return 1;
}

static int texture_layer_opaque(const Tex *e, const TextureLayerSource *source) {
    enum { OPACITY_UNTESTED, OPACITY_OPAQUE, OPACITY_OTHER };
    uint32_t decoded = 0;
    for (uint32_t i = 0; i < source->count; i++) {
        TextureLayerStripe *stripe = source->stripes[i];
        if (stripe->opacity == OPACITY_UNTESTED) {
            uint32_t local = 0;
            int opaque = astc_blocks_opaque_mt(stripe->data, stripe->span.size / 16, e->f.astc_bw, e->f.astc_bh,
                e->f.astc_srgb != 0, ASTC_OPAQUE_DECODES, &local, NULL);
            stripe->opacity = opaque && local <= ASTC_OPAQUE_DECODES ? OPACITY_OPAQUE : OPACITY_OTHER;
            stripe->opaque_decodes = stripe->opacity == OPACITY_OPAQUE ? (uint16_t)local : 0;
        }
        decoded += stripe->opaque_decodes;
        if (stripe->opacity != OPACITY_OPAQUE || decoded > ASTC_OPAQUE_DECODES) return 0;
    }
    return 1;
}

static int texture_layer_stage(Tex *e, const tex_t *recipe, const TextureLayerMip *mips,
                               const TextureSourceObservation *delta, VkConversionRefusal *refusal,
                               uint64_t *staged, uint64_t *peak, uint32_t *planes) {
    VkAstcRegion regions[MATERIAL_LAYER_REGIONS];
    const TextureLayerSource *source = e->source_layers;
    uint32_t layers = e->pub.layers, per_stripe = source->layers_per_stripe;
    uint32_t count = e->pub.levels * layers;
    for (uint32_t cursor = 0; cursor < count;) {
        VkDeviceSize bytes = 0;
        uint32_t n = 0;
        while (cursor < count && n < MATERIAL_LAYER_REGIONS) {
            uint32_t layer = cursor % layers, level = cursor / layers, stripe = layer / per_stripe;
            if (delta && !texture_source_span_dirty(delta, stripe)) {
                cursor++;
                continue;
            }
            const TextureLayerMip *m = &mips[level];
            if (n && bytes + m->bytes > MATERIAL_LAYER_STAGING) break;
            regions[n] = m->region;
            regions[n].src = bytes;
            regions[n].layer = layer;
            bytes += m->bytes;
            n++, cursor++;
        }
        if (!n) break;
        VkCommandBuffer cb = vk_upload_begin();
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation allocation = NULL;
        // A larger indivisible level makes its own required staging request through the shared budget.
        uint8_t *stage = vk_staging_conversion(bytes, &buffer, &allocation, refusal);
        if (!stage) {
            vk_upload_end();
            return 0;
        }
        int ready = 1;
        for (uint32_t i = 0; i < n; i++) {
            const VkAstcRegion *region = &regions[i];
            const TextureLayerMip *m = &mips[region->level];
            const TextureLayerStripe *stripe = source->stripes[region->layer / per_stripe];
            const uint8_t *layer = stripe->data + (region->layer % per_stripe) * recipe->L.layer_size;
            uint8_t *target = stage + region->src;
            if (region->bl) memcpy(target, layer + m->offset, (size_t)m->bytes);
            else if (nvn_deswizzle(&recipe->d, region->level, 0, layer, target, m->row_bytes)) {
                refusal->result = VK_ERROR_FORMAT_NOT_SUPPORTED;
                ready = 0;
                break;
            }
        }
        if (ready) {
            barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            ready = vk_astc_record_conversion(cb, buffer, bytes, regions, (int)n, e->f.astc_bw, e->f.astc_bh,
                e->f.astc_srgb, e->f.astc_bc, e->pub.image, e->pub.aspect, refusal) > 0;
            barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
        }
        vk_staging_conversion_finish(buffer, allocation, bytes, ready);
        vk_upload_end();
        if (!ready) return 0;
        *staged += bytes;
        if (*peak < bytes) *peak = bytes;
        *planes += n;
        extern void focused_conversion_array_stage(void);
        focused_conversion_array_stage();
    }
    return 1;
}

static void texture_layer_upload(Tex *e, VkConversionRefusal *refusal) {
    VkConversionRefusal optional = {.result = VK_ERROR_FORMAT_NOT_SUPPORTED};
    if (!refusal) refusal = &optional;
    const tex_t *recipe = e->source_recipe ? e->source_recipe : &e->t;
    const TextureLayerSource *source = e->source_layers;
    TextureLayerMip mips[MATERIAL_LEVELS];
    if (!texture_layer_mips(e, recipe, mips)) return;

    int bc = e->f.astc_bc;
    int narrowing = !e->material_restoring && bc == 1 && e->bc1_try && !e->n_up;
    if (!e->material_restoring && (bc == 2 || narrowing))
        bc = texture_layer_opaque(e, source) ? 2 : 1;
    const TextureSourceObservation *delta = bc == e->f.astc_bc && e->material &&
        e->material->resident.image ? e->source_layer_delta : NULL;
    if (!content_write_begin_selected(e, delta != NULL, refusal, delta)) return;
    if (bc != e->f.astc_bc && !astc_reformat(e, VK_NULL_HANDLE, bc, refusal)) {
        if (!narrowing) goto failed;
        // A BC3 allocation remains valid for opaque content when optional narrowing could not be admitted.
        delta = NULL;
    }
    e->bc1_try = 0;
    uint64_t staged = 0, peak = 0;
    uint32_t planes = 0;
    if (!texture_layer_stage(e, recipe, mips, delta, refusal, &staged, &peak, &planes)) {
        // A private prefix cannot satisfy the read. Hand off its upload batches so their capacity can retire.
        if (planes && !vk_device_is_lost()) vk_upload_flush(0);
        goto failed;
    }
    e->uploaded = 1;
    e->up_retry = 0;
    e->n_up++;
    e->chash_ok = 0;
    uint8_t digest[32];
    memcpy(digest, e->source_digest, sizeof digest);
    source_commit(e, &e->source_copy_stamp, 0);
    unsigned count = source->count;
    uint64_t captured = source->captured_bytes;
    int restoring = e->material_restoring;
    content_image_publish(e, digest, recipe->L.size);
    if (e->material && e->material->resident.image == e->pub.image && e->material->provider) {
        static unsigned reports;
        if (reports < 16) {
            reports++;
            rt_log("resource-core converted-array prepared format=%u nvn_format=%u width=%u height=%u layers=%u "
                   "mips=%u stripes=%u tile_h=%u tile_d=%u packed_h=%u converted=%u copied=%u "
                   "captured=%llu staged=%llu staging_peak=%llu "
                   "snapshot_live=%llu snapshot_peak=%llu restore=%d",
                e->pub.format, recipe->d.format, e->pub.width, e->pub.height, e->pub.layers, e->pub.levels,
                count, recipe->L.tileH, recipe->L.tileD, recipe->d.pkg_block_h,
                planes, e->pub.levels * e->pub.layers - planes,
                (unsigned long long)(restoring ? 0 : captured), (unsigned long long)staged, (unsigned long long)peak,
                (unsigned long long)layer_snapshot_bytes, (unsigned long long)layer_snapshot_high_water, restoring);
        }
        refusal->result = VK_SUCCESS;
    }
    return;

failed:
    // The image contains only a private prefix. Keep the source for ordered retry and never publish that image.
    e->uploaded = 0;
    e->up_retry = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + UP_RETRY_FRAMES;
    __atomic_add_fetch(&n_up_retry, 1, __ATOMIC_RELAXED);
}
