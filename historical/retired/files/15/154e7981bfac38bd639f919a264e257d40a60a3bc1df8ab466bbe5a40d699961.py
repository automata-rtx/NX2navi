"""Compose the live ASTC material path on the accepted stage 03 sources."""

import json
import sys
from pathlib import Path

root = Path(sys.argv[1]).resolve() if len(sys.argv) == 2 else Path(__file__).resolve().parent
base = root / "baseline" / "runtime"
lane = root / "lane" / "runtime"


def edit(name, replacements):
    source = (base / name).read_text(encoding="utf-8")
    for old, new in replacements:
        assert source.count(old) == 1, (name, old, source.count(old))
        source = source.replace(old, new)
    (lane / name).write_text(source, encoding="utf-8", newline="\n")


edit("vk_cpu_sample.h", [
    ('    uint8_t material_path, feedback_bypassed, attachments, exact_block;',
     '''    uint8_t material_path, feedback_bypassed, attachments, exact_block;
    uint8_t astc_policy, astc_width, astc_height, astc_srgb, conversion, replayed;
    VkTexImage exact_image;'''),
    ('VkTextureSampleStatus vk_cpu_sample_prepare_locked(int slot, VkTextureSample *, VkCpuSampleRead *);',
     '''// Stored outside the shared texture sample status enum because only a direct original read can cancel.
enum { VK_CPU_SAMPLE_CANCELED = VK_TEXTURE_SAMPLE_UNAVAILABLE + 1 };
int vk_cpu_sample_prepare_locked(int slot, VkTextureSample *, VkCpuSampleRead *);
void vk_exec_cpu_sample_retry_end(struct VkExec *);
'''.rstrip()),
])

edit("vk_texture_content.h", [
    ('    RcRegistryReadVersion version;\n    uint8_t digest[32];\n} MaterialSource;',
     '''    RcRegistryReadVersion version;
    uint8_t digest[32];
    uint8_t astc_policy;
    uint32_t restore_readers;
} MaterialSource;

enum { MATERIAL_ASTC_GPU_BC_V1 = 1, MATERIAL_ASTC_ALLOW_BC1 = 2 };

static uint8_t material_astc_policy(const TexVkFormat *format) {
    if (!format->astc_bw || !format->astc_bh || !format->astc_bc ||
        vk_astc_mode() != VK_ASTC_GPU || !vk_astc_bc()) return 0;
    return MATERIAL_ASTC_GPU_BC_V1 | (vk_astc_bc1() ? MATERIAL_ASTC_ALLOW_BC1 : 0);
}

static int material_astc_format_valid(const TexVkFormat *format, uint8_t policy) {
    if (!policy || !format->astc_bw || !format->astc_bh) return 0;
    if (format->astc_bc == 1)
        return format->vk == (format->astc_srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK);
    if (format->astc_bc == 2 && (policy & MATERIAL_ASTC_ALLOW_BC1))
        return format->vk == (format->astc_srgb ? VK_FORMAT_BC1_RGB_SRGB_BLOCK : VK_FORMAT_BC1_RGB_UNORM_BLOCK);
    return 0;
}

static int material_astc_representation(const TextureMaterial *material, const MaterialSource *source,
                                        uint8_t policy) {
    if (!policy || source->astc_policy != policy || !source->bytes || source->recipe.mem != source->bytes ||
        source->size != source->recipe.L.size || !material_astc_format_valid(&source->format, policy)) return 0;
    // The opacity decision may select another BC format, but no other part of the prepared image can change.
    ImgKey expected = source->intent;
    expected.format = source->format.vk;
    const VkTexImage *image = &source->representation;
    return !memcmp(&material->key, &expected, sizeof expected) && image->format == expected.format &&
        image->width == expected.w && image->height == expected.h && image->levels == expected.levels &&
        image->layers == 1 && image->samples == 1 && !image->skip && image->view_type == VK_IMAGE_VIEW_TYPE_2D &&
        source->recipe.d.target == NVN_TEXTURE_TARGET_2D;
}

static int material_astc_source_matches(const Tex *entry, const TextureMaterial *material,
                                        const MaterialSource *source, uint8_t policy) {
    if (!material_astc_representation(material, source, policy) ||
        memcmp(&source->intent, &entry->material_intent, sizeof source->intent) ||
        source->format.ideal != entry->f.ideal || source->format.astc_bw != entry->f.astc_bw ||
        source->format.astc_bh != entry->f.astc_bh || source->format.astc_srgb != entry->f.astc_srgb)
        return 0;
    TexKey recipe;
    make_key(&source->recipe, &recipe);
    recipe.addr = entry->key.addr;
    return !memcmp(&recipe, &entry->key, sizeof recipe);
}'''),
    ('''        freed += ((MaterialSource *)m->provider)->size;''',
     '''        const MaterialSource *provider = m->provider;
        if (provider->restore_readers) continue;
        freed += provider->size;'''),
    ('            p->recipe.mem = p->bytes; p->representation.image = VK_NULL_HANDLE;',
     '''            p->recipe.mem = p->bytes; p->representation.image = VK_NULL_HANDLE;
            if (e->t.d.target == NVN_TEXTURE_TARGET_2D && e->pub.layers == 1 && !e->pub.skip)
                p->astc_policy = material_astc_policy(&p->format);'''),
    ('static void content_upload_reconstructed(Tex *);',
     'static void content_upload_reconstructed(Tex *, VkConversionRefusal *);'),
    ('static int content_restore(Tex *e, TextureMaterial *m, const TextureSourceStamp *stamp) {',
     '''static int content_restore_mode(Tex *e, TextureMaterial *m, const TextureSourceStamp *stamp,
                                VkConversionRefusal *refusal) {
    if (refusal) *refusal = (VkConversionRefusal){.result = VK_ERROR_FORMAT_NOT_SUPPORTED};'''),
    ('    if (!p || m->retired || !m->ready) return 0;',
     '''    if (!p || m->retired || !m->ready) return 0;
    if (refusal && !material_astc_representation(m, p, material_astc_policy(&p->format))) return 0;'''),
    ('''    MaterialCertificate *c = &material_certificates[content_source_bucket(e->key.addr)];
    if (c->slot && !memcmp(&c->source, &e->key, sizeof e->key)) c->slot = 0;''',
     '''    if (!e->detached_read) {
        MaterialCertificate *c = &material_certificates[content_source_bucket(e->key.addr)];
        if (c->slot && !memcmp(&c->source, &e->key, sizeof e->key)) c->slot = 0;
    }'''),
    ('''        tex_gen_bump(e->key.addr);
        material_stats.restored++;''',
     '''        if (!e->detached_read) tex_gen_bump(e->key.addr);
        material_stats.restored++;'''),
    ('''        !content_image_eligible(e) || (!e->material && (!e->alloc || !e->pub.image))) return;
    TextureMaterial *m = e->material;''',
     '''        (e->detached_read ? !exact : !content_image_eligible(e)) ||
        (!e->material && (!e->alloc || !e->pub.image))) return;
    TextureMaterial *m = e->material;'''),
    ('''    if (m->cached) content_unpin(m->index_slot - 1, 0);
    unsigned at = content_image_bucket(digest);
    if (material_slots[at].material) {
        if (memcmp(material_slots[at].digest, digest, 32)) material_stats.collisions++;
        content_unpin(at, 0);
    }
    MaterialSlot *s = &material_slots[at];
    *s = (MaterialSlot){.material = m, .source = content_image_key(e), .intent = e->material_intent,
        .representation = e->pub, .format = e->f, .source_bytes = bytes};
    s->representation.image = VK_NULL_HANDLE; // Representation metadata does not own a resident instance.
    memcpy(s->digest, digest, 32);
    m->ready = 1;''',
     '''    m->ready = 1;'''),
    ('''    m->index_slot = at + 1;
    texture_material_cache(m, 1);
    texture_material_note_use(m, vk_exec_recording_fence(), submit_epoch);
    memcpy(e->source_digest, digest, 32);
    e->source_digest_valid = 1;
    content_certificate(e, at);''',
     '''    texture_material_note_use(m, vk_exec_recording_fence(), submit_epoch);
    memcpy(e->source_digest, digest, 32);
    e->source_digest_valid = 1;
    if (e->detached_read) return; // This frozen operation cannot update any current source association.
    if (m->cached) content_unpin(m->index_slot - 1, 0);
    unsigned at = content_image_bucket(digest);
    if (material_slots[at].material) {
        if (memcmp(material_slots[at].digest, digest, 32)) material_stats.collisions++;
        content_unpin(at, 0);
    }
    MaterialSlot *s = &material_slots[at];
    *s = (MaterialSlot){.material = m, .source = content_image_key(e), .intent = e->material_intent,
        .representation = e->pub, .format = e->f, .source_bytes = bytes};
    s->representation.image = VK_NULL_HANDLE;
    memcpy(s->digest, digest, 32);
    m->index_slot = at + 1;
    texture_material_cache(m, 1);
    content_certificate(e, at);'''),
    ('''        if (m->cached) content_certificate(e, m->index_slot - 1);
        tex_gen_bump(e->key.addr);
        return 1;''',
     '''        if (!e->detached_read) {
            if (m->cached) content_certificate(e, m->index_slot - 1);
            tex_gen_bump(e->key.addr);
        }
        return 1;'''),
    ('''    if (!image && vma_image(vk_ctx(), &ci, k, &image, &alloc) != VK_SUCCESS) {
        tex_deferred = 1;
        return 0;
    }''',
     '''    if (!image && vma_image_prepare(vk_ctx(), &ci, k, &image, &alloc, "texture restore", refusal) != VK_SUCCESS) {
        if (!refusal) tex_deferred = 1;
        return 0;
    }'''),
    ('    content_upload_reconstructed(e);', '    content_upload_reconstructed(e, refusal);'),
    ('''        e->pub.image = VK_NULL_HANDLE; e->alloc = NULL; e->bytes = 0; e->uploaded = 0;
        tex_deferred = 1;''',
     '''        e->pub.image = VK_NULL_HANDLE; e->alloc = NULL; e->bytes = 0; e->uploaded = 0;
        if (!refusal) tex_deferred = 1;'''),
    ('''    if (m->cached) content_certificate(e, m->index_slot - 1);
    return 1;
}
// Allocate and preserve''',
     '''    if (!e->detached_read && m->cached) content_certificate(e, m->index_slot - 1);
    return 1;
}

static int content_restore(Tex *e, TextureMaterial *m, const TextureSourceStamp *stamp) {
    return content_restore_mode(e, m, stamp, NULL);
}

// Allocate and preserve'''),
    ('static int content_write_begin(Tex *e, int preserve) {',
     'static int content_write_begin_mode(Tex *e, int preserve, VkConversionRefusal *refusal) {'),
    ('''    if (!image && vma_image(c, &ci, k, &image, &alloc) != VK_SUCCESS) {
        content_reclaim(preserve ? source.bytes : old->resident.bytes, 1);
        if (vma_image(c, &ci, k, &image, &alloc) != VK_SUCCESS) {''',
     '''    if (!image && vma_image_prepare(c, &ci, k, &image, &alloc, "texture write", refusal) != VK_SUCCESS) {
        if (!refusal) content_reclaim(preserve ? source.bytes : old->resident.bytes, 1);
        if (refusal || vma_image(c, &ci, k, &image, &alloc) != VK_SUCCESS) {'''),
    ('''            rt_fatal("vk: cannot allocate private texture contents for a required write (%ux%u)", k->w, k->h);''',
     '''            if (!refusal)
                rt_fatal("vk: cannot allocate private texture contents for a required write (%ux%u)", k->w, k->h);'''),
    ('''    if (e->released) rel_bytes += own.size;
    tex_gen_bump(e->key.addr);
    material_stats.cow++;
    return 1;
}''',
     '''    if (e->released) rel_bytes += own.size;
    if (!e->detached_read) tex_gen_bump(e->key.addr);
    material_stats.cow++;
    return 1;
}

static int content_write_begin(Tex *e, int preserve) {
    return content_write_begin_mode(e, preserve, NULL);
}'''),
])

edit("vk_texture.c", [
    ('    uint8_t bc1_try;', '    uint8_t detached_read;\n    uint8_t bc1_try;'),
    ('#include "vk_cpu_sample.h"', '#include "vk_cpu_sample.h"\n#include "vk_converted_staging.h"'),
    ('static int cpu_sample_shape(const tex_t *t, const view_t *view);',
     'static int cpu_sample_shape(const tex_t *t, const view_t *view, uint8_t *astc_policy);'),
    ('    uint64_t cpu_sample_mapping;  // Original mapping cutoff of the direct CPU sample registration.',
     '''    uint64_t cpu_sample_mapping;  // Original mapping cutoff of the direct CPU sample registration.
    uint8_t cpu_sample_astc_policy;'''),
    ('    int cpu_sample = cpu_sample_shape(t, v);',
     '''    uint8_t astc_policy;
    int cpu_sample = cpu_sample_shape(t, v, &astc_policy);'''),
    ('        (!cpu_sample || mem_mapping_range_unchanged((uintptr_t)t->mem, t->L.size, s->cpu_sample_mapping));',
     '''        (!cpu_sample || (astc_policy == s->cpu_sample_astc_policy &&
         mem_mapping_range_unchanged((uintptr_t)t->mem, t->L.size, s->cpu_sample_mapping)));'''),
    ('    s->cpu_sample_mapping = cpu_sample ? mem_mapping_serial() : 0;',
     '''    s->cpu_sample_mapping = cpu_sample ? mem_mapping_serial() : 0;
    s->cpu_sample_astc_policy = cpu_sample ? astc_policy : 0;'''),
    ('''static VkResult vma_image_mode(VkCtx *c, const VkImageCreateInfo *ci, const ImgKey *ik, VkImage *img, VmaAllocation *alloc,
                               int required, const char *purpose, int *capacity_failure) {''',
     '''static VkResult vma_image_mode_ex(VkCtx *c, const VkImageCreateInfo *ci, const ImgKey *ik, VkImage *img,
                                  VmaAllocation *alloc, int required, const char *purpose, int *capacity_failure,
                                  VkConversionRefusal *refusal) {'''),
    ('''    return texture_image_allocate(c, ci, &ai, img, alloc, required, purpose, capacity_failure);
}''',
     '''    return texture_image_allocate_mode(c, ci, &ai, img, alloc, required, purpose, capacity_failure, refusal);
}

static VkResult vma_image_mode(VkCtx *c, const VkImageCreateInfo *ci, const ImgKey *ik, VkImage *img,
                               VmaAllocation *alloc, int required, const char *purpose, int *capacity_failure) {
    return vma_image_mode_ex(c, ci, ik, img, alloc, required, purpose, capacity_failure, NULL);
}

static VkResult vma_image_prepare(VkCtx *c, const VkImageCreateInfo *ci, const ImgKey *ik, VkImage *img,
                                 VmaAllocation *alloc, const char *purpose, VkConversionRefusal *refusal) {
    return vma_image_mode_ex(c, ci, ik, img, alloc, !refusal, purpose, NULL, refusal);
}'''),
    ('static int astc_reformat(Tex *e, VkCommandBuffer cb, int bc) {',
     'static int astc_reformat(Tex *e, VkCommandBuffer cb, int bc, VkConversionRefusal *refusal) {'),
    ('    int required = bc == 1 && !pool_ctx;', '    int required = bc == 1 && !pool_ctx && !refusal;'),
    ('''    if (!img && vma_image_mode(c, &ci, &nk, &img, &a, required, "ASTC alpha", NULL) != VK_SUCCESS) {''',
     '''    if (!img && vma_image_mode_ex(c, &ci, &nk, &img, &a, required, "ASTC alpha", NULL, refusal) != VK_SUCCESS) {'''),
    ('''    tex_gen_bump(e->key.addr);
    if (bc == 2) n_bc1_made++''',
     '''    if (!e->detached_read) tex_gen_bump(e->key.addr);
    if (bc == 2) n_bc1_made++'''),
    ('static void upload(Tex *e, const VkDirtyPages *dirty, int tracked, const TextureSourceObservation *observed) {',
     '''static void upload(Tex *e, const VkDirtyPages *dirty, int tracked, const TextureSourceObservation *observed);

static void upload_mode(Tex *e, const VkDirtyPages *dirty, int tracked, const TextureSourceObservation *observed,
                        VkConversionRefusal *refusal) {
    const int conversion = refusal != NULL;
    if (refusal) *refusal = (VkConversionRefusal){.result = VK_ERROR_FORMAT_NOT_SUPPORTED};'''),
    ('    if (!content_write_begin(e, !snapshot)) return;',
     '    if (!content_write_begin_mode(e, !snapshot, refusal)) return;'),
    ('    int material_ready = snapshot && e->source_digest_valid;',
     '''    int material_ready = snapshot && e->source_digest_valid;
    int retained_digest = conversion && material_ready;'''),
    ('    if (!bpb || !t->mem) { content_source_discard(e); return; }',
     '    if (!bpb || !t->mem) { if (!conversion) content_source_discard(e); return; }'),
    ('    int bc1 = e->f.astc_bc == 2, try1 = e->bc1_try && e->f.astc_bc == 1 && !e->n_up, opq = 1;',
     '''    const MaterialSource *reconstruction = e->material_restoring ? e->material->provider : NULL;
    // Restore has already checked the version's recipe, final shape and converter policy. Run its converter
    // on the same owned input using the saved BC format, without a new opacity or representation decision.
    int exact_conversion = conversion && reconstruction && reconstruction->astc_policy &&
        reconstruction->bytes == e->source_copy;
    int bc1 = !exact_conversion && e->f.astc_bc == 2;
    int try1 = !exact_conversion && e->bc1_try && e->f.astc_bc == 1 && !e->n_up;
    int opq = 1;'''),
    ('!astc_reformat(e, VK_NULL_HANDLE, 1)', '!astc_reformat(e, VK_NULL_HANDLE, 1, refusal)'),
    ('astc_reformat(e, VK_NULL_HANDLE, 2);', 'astc_reformat(e, VK_NULL_HANDLE, 2, refusal);'),
    ('!astc_reformat(e, cb, 1)', '!astc_reformat(e, cb, 1, refusal)'),
    ('astc_reformat(e, cb, 2);', 'astc_reformat(e, cb, 2, refusal);'),
    ('''            free(ar), free(rg);
            content_source_discard(e);
            return;''',
     '''            free(ar), free(rg);
            if (!conversion) content_source_discard(e);
            return;'''),
    ('        uint8_t *stg = agpu && (acheck || !astc_arena()) ? vk_staging(size, &sb, NULL) : vk_staging_at(size, &sb, &soff);',
     '''        int arena = !agpu || (!acheck && astc_arena());
        VmaAllocation converted_source = NULL;
        uint8_t *stg = conversion ? vk_staging_conversion(size, &sb, &converted_source, refusal) :
            arena ? vk_staging_at(size, &sb, &soff) : vk_staging(size, &sb, NULL);
        if (!stg) {
            vk_upload_end();
            if (conversion && try1) e->bc1_try = 1;
            no_mem = 1;
            break;
        }'''),
    ('''            checked = widen_failed ? -1
                    : vk_astc_record(cb, sb, size, ar, (int)n, e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb, e->f.astc_bc,
                                     e->pub.image, e->pub.aspect, rbuf);''',
     '''            checked = widen_failed ? -1 : refusal
                    ? vk_astc_record_conversion(cb, sb, size, ar, (int)n, e->f.astc_bw, e->f.astc_bh,
                                            e->f.astc_srgb, e->f.astc_bc, e->pub.image, e->pub.aspect, refusal)
                    : vk_astc_record(cb, sb, size, ar, (int)n, e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb, e->f.astc_bc,
                                    e->pub.image, e->pub.aspect, rbuf);'''),
    ('''        barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
        vk_upload_end();
    }
    if (parts > 1)''',
     '''        if (converted_source) vk_staging_conversion_finish(sb, converted_source, size, checked > 0);
        barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
        vk_upload_end();
    }
    if (parts > 1)'''),
    ('''    e->wt_n = 0;
    e->uploaded = 1;
    e->n_up++;

    // The decode had no memory''',
     '''    e->wt_n = 0;
    e->uploaded = 1;
    // A staging refusal before opacity selection does not consume the first-upload decision.
    if (!conversion || !no_mem || !e->bc1_try) e->n_up++;

    // The decode had no memory'''),
    ('''    content_source_discard(e);
    perf_end(PERF_TEX, p0);''',
     '''    if (!conversion || !e->source_copy) content_source_discard(e);
    else if (retained_digest) {
        memcpy(e->source_digest, material_digest, sizeof material_digest);
        e->source_digest_valid = 1;
    }
    perf_end(PERF_TEX, p0);'''),
    ('''static void content_upload_reconstructed(Tex *e) {
    upload(e, NULL, 0, NULL);
}''',
     '''static void upload(Tex *e, const VkDirtyPages *dirty, int tracked, const TextureSourceObservation *observed) {
    upload_mode(e, dirty, tracked, observed, NULL);
}

static void content_upload_reconstructed(Tex *e, VkConversionRefusal *refusal) {
    upload_mode(e, NULL, 0, NULL, refusal);
}'''),
])

edit("vk_cpu_sample_source.inc", [
    ('''    if (!slot->finalized && slot->cpu_sample_mapping)
        return 1;''',
     '''    if (!slot->finalized && slot->cpu_sample_mapping)
        return !slot->cpu_sample_astc_policy || !vk_hdr_track;'''),
    ('    CPU_SAMPLE_READ_STALE, CPU_SAMPLE_UNAVAILABLE, CPU_SAMPLE_REASON_COUNT',
     '    CPU_SAMPLE_READ_STALE, CPU_SAMPLE_UNAVAILABLE, CPU_SAMPLE_CONVERTED_RECIPE, CPU_SAMPLE_REASON_COUNT'),
    ('    static uint8_t counts[3][CPU_SAMPLE_REASON_COUNT]; // Texture lock held.\n    uint8_t *reports = counts[read->layers > 1 ? 2 : read->levels > 1];',
     '''    static uint8_t counts[4][CPU_SAMPLE_REASON_COUNT]; // Texture lock held.
    uint8_t *reports = counts[read->astc_policy ? 3 : read->layers > 1 ? 2 : read->levels > 1];'''),
    ('        "source-uncertain", "untracked", "capture-refused", "read-stale", "native-unavailable"',
     '        "source-uncertain", "untracked", "capture-refused", "read-stale", "native-unavailable", "converted-recipe"'),
    ('static int cpu_sample_shape(const tex_t *t, const view_t *view) {',
     '''static int cpu_sample_shape(const tex_t *t, const view_t *view, uint8_t *astc_policy) {
    *astc_policy = 0;'''),
    ('''    if ((d->format >= NVN_FORMAT_RGBA_ASTC_4x4 && d->format <= NVN_FORMAT_RGBA_ASTC_12x12_SRGB) ||
        !tex_vk_format(d->format, &native) || native.vk != native.ideal ||
        native.depth || native.stencil || native.expand_rgb || native.astc_bw) return 0;''',
     '''    if (!tex_vk_format(d->format, &native) || native.depth || native.stencil || native.expand_rgb) return 0;
    int astc = d->format >= NVN_FORMAT_RGBA_ASTC_4x4 && d->format <= NVN_FORMAT_RGBA_ASTC_12x12_SRGB;
    if (astc) {
        if (array || native.vk == native.ideal) return 0;
        *astc_policy = material_astc_policy(&native);
        if (!material_astc_format_valid(&native, *astc_policy)) return 0;
    } else if (native.vk != native.ideal || native.astc_bw) return 0;'''),
    ('    if (!provider || !material->ready || provider->size != read->size || !rc_input_exact(&material->input)) return NULL;',
     '''    if (!provider || !material->ready || provider->size != read->size || !rc_input_exact(&material->input)) return NULL;
    if (read->astc_policy && !material_astc_source_matches(entry, material, provider, read->astc_policy)) return NULL;'''),
    ('    read->nvn_format = slot->t.d.format;',
     '''    read->nvn_format = slot->t.d.format;
    read->astc_policy = slot->cpu_sample_astc_policy;
    // Enter the operation's ordered turn before acquiring any converted read, including a clean reuse.
    // A later binding in this command must not force a replay of its already acquired original source.
    if (read->astc_policy && vk_exec_turn_due()) goto deferred;'''),
    ('static int cpu_sample_replace_raw(Tex *entry) {',
     'static int cpu_sample_replace_raw(Tex *entry, VkConversionRefusal *refusal) {'),
    ('    if (!image && vma_image(vk_ctx(), &create, key, &image, &allocation) != VK_SUCCESS) return 0;',
     '''    if (!image && vma_image_prepare(vk_ctx(), &create, key, &image, &allocation,
                                    "CPU sample replacement", refusal) != VK_SUCCESS) return 0;'''),
    ('''    vk_exec_image_gone(old_image);
    vk_defer_image(old_image, old_allocation);
    tex_gen_bump(entry->key.addr);''',
     '''    if (old_image) {
        vk_exec_image_gone(old_image);
        vk_defer_image(old_image, old_allocation);
    }
    if (!entry->detached_read) tex_gen_bump(entry->key.addr);'''),
    ('static int cpu_sample_upload(Tex *entry,',
     '''static void cpu_sample_conversion_event(const VkCpuSampleRead *read, const char *state) {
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

static int cpu_sample_upload(Tex *entry,'''.replace('\n #include', '\n#include')),
    ('''static int cpu_sample_upload(Tex *entry, VkCpuSampleRead *read, const TextureSourceObservation *observation,
                             const uint8_t *captured, const TextureSourceAuthority *authority) {
    if (captured''',
     '''static int cpu_sample_upload(Tex **selected, Tex *frozen, VkCpuSampleRead *read,
                             const TextureSourceObservation *observation, const uint8_t *captured,
                             const TextureSourceAuthority *authority) {
    Tex *entry = *selected;
    if (captured'''),
    ('''    if (entry->uploaded && !entry->material && (!entry->alloc || !cpu_sample_replace_raw(entry))) goto discard;''',
     '''    int replace = entry->uploaded && !entry->material;
    if (replace && !read->astc_policy && (!entry->alloc || !cpu_sample_replace_raw(entry, NULL))) goto discard;'''),
    ('''    upload(entry, NULL, 0, observation);
    return entry->uploaded && !entry->up_retry && entry->material && entry->material->ready &&
        entry->material->provider && rc_input_equal(&entry->material->input, &read->version.input);''',
     '''    if (!read->astc_policy) {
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
    return cpu_sample_retry_upload(selected, frozen, read, observation, &refusal);'''),
    ('VkTextureSampleStatus vk_cpu_sample_prepare_locked(int id, VkTextureSample *sample, VkCpuSampleRead *read) {',
     'int vk_cpu_sample_prepare_locked(int id, VkTextureSample *sample, VkCpuSampleRead *read) {'),
    ('    TexSlot *slot = &tslots[id];\n    read->slot = id;',
     '''    TexSlot *slot = &tslots[id];
    TexSlot original = *slot;
    Tex frozen = {0};
    read->slot = id;'''),
    ('''    if (entry->pub.format != entry->f.ideal || entry->pub.levels != read->levels || entry->pub.width != read->width ||
        entry->pub.height != read->height || entry->pub.layers != read->layers || entry->pub.samples != 1 || entry->pub.skip) {''',
     '''    if (entry->pub.levels != read->levels || entry->pub.width != read->width ||
        entry->pub.height != read->height || entry->pub.layers != read->layers || entry->pub.samples != 1 || entry->pub.skip ||
        (read->astc_policy ? !material_astc_format_valid(&entry->f, read->astc_policy) :
                             entry->pub.format != entry->f.ideal)) {'''),
    ('    read->format = entry->pub.format;\n    if (entry->source_registration.id',
     '''    if (read->astc_policy && entry->material && entry->material->provider &&
        !material_astc_source_matches(entry, entry->material, entry->material->provider, read->astc_policy)) {
        reason = CPU_SAMPLE_CONVERTED_RECIPE;
        goto compatibility;
    }
    if (entry->source_registration.id'''),
    ('    read->image = entry->pub.image;\n    read->instance',
     '''    if (read->astc_policy) {
        const MaterialSource *converted = material->provider;
        if (!material_astc_source_matches(entry, material, converted, read->astc_policy) ||
            converted->format.vk != entry->pub.format || !rc_input_equal(&material->input, &read->version.input))
            goto unavailable;
        read->conversion = converted->format.astc_bc;
        read->astc_width = converted->format.astc_bw;
        read->astc_height = converted->format.astc_bh;
        read->astc_srgb = converted->format.astc_srgb;
    }
    read->format = entry->pub.format;
    read->image = entry->pub.image;
    read->instance'''),
    ('''        if (!cpu_sample_upload(entry, read, &observation, read->exact_block ? captured : NULL, &authority)) goto unavailable;
        material = entry->material;
        read->material_path = 1;''',
     '''        read->material_path = 1;
        if (!cpu_sample_upload(&entry, &frozen, read, &observation, read->exact_block ? captured : NULL, &authority))
            goto unavailable;
        material = entry->material;'''),
    ('''        registry_result = rc_registry_read_commit(registry, &authority.ordered, &material->input, &read->version);''',
     '''        if (!entry->pub.image && vk_exec_turn_due()) goto deferred;
        registry_result = rc_registry_read_commit(registry, &authority.ordered, &material->input, &read->version);'''),
    ('''            if (vk_exec_turn_due()) goto deferred;
            // Reconstruct the already acquired version from its owned upload recipe.
            if (!content_restore(entry, material, read->exact_block ? NULL : &observation.stamp)) goto unavailable;
            read->material_path = 2;''',
     '''            read->material_path = 2;
            // Reconstruct the already acquired version from its owned upload recipe.
            const TextureSourceStamp *stamp = read->exact_block ? NULL : &observation.stamp;
            VkConversionRefusal refusal;
            if (!content_restore_mode(entry, material, stamp, read->astc_policy ? &refusal : NULL)) {
                if (!read->astc_policy || !cpu_sample_retry_restore(&entry, &frozen, material, read, &refusal))
                    goto unavailable;
            }'''),
    ('    if (!material->resident.image) {\n            read->material_path = 2;',
     '    if (!entry->pub.image || !material->resident.image) {\n            read->material_path = 2;'),
    ('''    touch(entry);
    slot->ce = entry;''',
     '''    content_use(entry);
    if (entry == &frozen) {
        // The exact prior registration may now be gone. Only this operation's recording owns the prepared version.
        read->exact_image = entry->pub;
        sample->image = &read->exact_image;
        int has_view;
        slot_result_view(&original, entry, &sample->view, &has_view);
        sample->has_view = has_view;
        cpu_sample_detached_dispose(&frozen);
        cpu_sample_reason(read, CPU_SAMPLE_RAW_IMPORT, RC_REGISTRY_OK);
        return VK_TEXTURE_SAMPLE_READY;
    }
    touch(entry);
    slot->ce = entry;'''),
    ('''unavailable:
    cpu_sample_reason(read, CPU_SAMPLE_UNAVAILABLE, registry_result);''',
     '''unavailable:
    cpu_sample_detached_dispose(&frozen);
    if (read->astc_policy) {
        if (read->version.id) {
            if (vk_device_is_lost()) return vk_cpu_sample_cancel_locked(read);
            cpu_sample_conversion_failed(read, VK_ERROR_FORMAT_NOT_SUPPORTED, "exact material or view unavailable");
        }
        if (vk_texture_deferred()) goto deferred;
        reason = CPU_SAMPLE_UNAVAILABLE;
        goto compatibility;
    }
    cpu_sample_reason(read, CPU_SAMPLE_UNAVAILABLE, registry_result);'''),
    ('        rc_input_equal(&instance->material->input, &read->version.input) && batch && texture_use_find(batch->buckets, instance);',
     '''        rc_input_equal(&instance->material->input, &read->version.input) &&
        (!read->astc_policy || instance->material->key.format == read->format) &&
        batch && texture_use_find(batch->buckets, instance);'''),
])

edit("vk_texture_allocation.h", [
    ('''static VkResult texture_image_allocate(VkCtx *c, const VkImageCreateInfo *image,
                                        const VmaAllocationCreateInfo *allocation, VkImage *out,
                                        VmaAllocation *memory, int required, const char *purpose, int *capacity_failure) {
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = required};''',
     '''static VkResult texture_image_allocate_mode(VkCtx *c, const VkImageCreateInfo *image,
                                        const VmaAllocationCreateInfo *allocation, VkImage *out,
                                        VmaAllocation *memory, int required, const char *purpose,
                                        int *capacity_failure, VkConversionRefusal *refusal) {
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = required || refusal,
                            .dependency = refusal ? &refusal->dependency : NULL};
    if (refusal) *refusal = (VkConversionRefusal){.required = 1};'''),
    ('''    VkResult result = resource_core_vma_create_image(&request, c->vma, image, allocation, out, memory, NULL, &admission);
    if (result == VK_SUCCESS''',
     '''    VkResult result = resource_core_vma_create_image(&request, c->vma, image, allocation, out, memory, NULL, &admission);
    if (refusal) {
        refusal->result = result == VK_NOT_READY && admission == RC_ADMISSION_UNSUPPORTED ?
            VK_ERROR_FORMAT_NOT_SUPPORTED : result;
        return result;
    }
    if (result == VK_SUCCESS'''),
    ('''    return result;
}''',
     '''    return result;
}

static VkResult texture_image_allocate(VkCtx *c, const VkImageCreateInfo *image,
                                        const VmaAllocationCreateInfo *allocation, VkImage *out,
                                        VmaAllocation *memory, int required, const char *purpose, int *capacity_failure) {
    return texture_image_allocate_mode(c, image, allocation, out, memory, required, purpose, capacity_failure, NULL);
}'''),
])

native_retirement_guard = ""
if "VkNativeImageHold *native;" in (base / "vk_memory.c").read_text(encoding="utf-8"):
    native_retirement_guard = "\n        if (d->native && d->native->uses) continue;"

edit("vk_memory.c", [
    ('#include "vk_exec.h"', '#include "vk_exec.h"\n#include "vk_converted_staging.h"'),
    ('''typedef struct { VkBuffer buf; VmaAllocation alloc; VkDeviceSize size; } Staging;   // size: the VkBuffer's own''',
     '''typedef struct { VkBuffer buf; VmaAllocation alloc; VkDeviceSize size; int one_use; } Staging;'''),
    ('''        if (stg_ncache < STG_CACHE && stg_cache_bytes + b->stg[i].size <= STG_CACHE_BYTES) {''',
     '''        if (!b->stg[i].one_use && stg_ncache < STG_CACHE && stg_cache_bytes + b->stg[i].size <= STG_CACHE_BYTES) {'''),
    ('void *vk_staging(VkDeviceSize size, VkBuffer *buf, VmaAllocation *alloc) {',
     'static void *staging_mode(VkDeviceSize size, VkBuffer *buf, VmaAllocation *alloc, VkConversionRefusal *refusal) {'),
    ('''    if (!__atomic_load_n(&stg_pool_tried, __ATOMIC_ACQUIRE)) {''',
     '''    if (!refusal && !__atomic_load_n(&stg_pool_tried, __ATOMIC_ACQUIRE)) {'''),
    ('''    if (stg_pool && bi.size <= STG_BLOCK / 2) aci.pool = stg_pool;''',
     '''    if (!refusal && stg_pool && bi.size <= STG_BLOCK / 2) aci.pool = stg_pool;'''),
    ('''    VkResult r = staging_create(c, &bi, &aci, &b, &a, &info, &admission);
    if ((r == VK_ERROR_OUT_OF_DEVICE_MEMORY''',
     '''    VkResult r;
    if (refusal) {
        *refusal = (VkConversionRefusal){.required = 1};
        RcVmaRequest request = {.producer = RC_BUDGET_STAGE, .required = 1, .dependency = &refusal->dependency};
        aci.pool = NULL;
        r = resource_core_vma_create_buffer(&request, c->vma, &bi, &aci, &b, &a, &info, &admission);
    } else r = staging_create(c, &bi, &aci, &b, &a, &info, &admission);
    if ((r == VK_ERROR_OUT_OF_DEVICE_MEMORY'''),
    ('''    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_NOT_READY) {
        VkResult first = r;''',
     '''    if (refusal) {
        refusal->result = r == VK_NOT_READY && admission == RC_ADMISSION_UNSUPPORTED ? VK_ERROR_FORMAT_NOT_SUPPORTED : r;
        if (r != VK_SUCCESS) return NULL;
    }
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_NOT_READY) {
        VkResult first = r;'''),
    ('''// A range of the staging arena for an upload''',
     '''void *vk_staging(VkDeviceSize size, VkBuffer *buf, VmaAllocation *alloc) {
    return staging_mode(size, buf, alloc, NULL);
}

// A range of the staging arena for an upload'''),
    ('''    return k->map + at;
}

uint64_t vk_upload_flush''',
     '''    return k->map + at;
}

void *vk_staging_conversion(VkDeviceSize size, VkBuffer *buf, VmaAllocation *allocation, VkConversionRefusal *refusal) {
    return staging_mode(size, buf, allocation, refusal);
}

void vk_staging_conversion_finish(VkBuffer buffer, VmaAllocation allocation, VkDeviceSize size, int recorded) {
    if (recorded) {
        if (open_b.nstg == open_b.cap) grow((void **)&open_b.stg, &open_b.cap, sizeof *open_b.stg);
        open_b.stg[open_b.nstg++] = (Staging){.buf = buffer, .alloc = allocation, .size = size, .one_use = 1};
        open_b.staging_bytes += size;
    } else resource_core_vma_destroy_buffer(vk_ctx()->vma, buffer, allocation);
}

uint64_t vk_upload_flush'''),
    ('''void vk_mem_stats(VkMemStats *s) {''',
     '''VkConversionPrior vk_conversion_prior(const RcVmaDependency *dependency, uint64_t original_fence) {
    VkConversionPrior prior = {0};
    if (!dependency->selected || !original_fence) return prior;
    plat_once(&cmd_once, cmd_init, NULL);
    plat_rmutex_lock(&cmd_lock);
    uint64_t fence_done = vk_sync_fence_done();
    uint64_t handed = vk_sync_handed_final_fence();
    for (int i = 0; i < ndead; i++) {
        const Dead *d = &dead[i];
        if (!d->alloc || d->tl >= original_fence || d->tl > handed || d->seq > submitted_seq ||
            (d->tl <= fence_done && d->seq <= done_seq)) continue;'''+native_retirement_guard+'''
        if (!resource_core_vma_dependency_retirement(dependency, d->alloc)) continue;
        prior.fence = d->tl > fence_done ? d->tl : 0;
        prior.upload = d->seq > done_seq ? d->seq : 0;
        break;
    }
    // One-use conversion staging is destroyed on its own handed upload's completion.
    for (int i = 0; !prior.fence && !prior.upload && i < ninflight; i++) {
        const Batch *batch = &inflight[i];
        for (int j = 0; j < batch->nstg; j++) {
            const Staging *staging = &batch->stg[j];
            if (!staging->one_use || !resource_core_vma_dependency_candidate(dependency, staging->alloc)) continue;
            prior.upload = batch->seq;
            break;
        }
    }
    plat_rmutex_unlock(&cmd_lock);
    return prior;
}

void vk_mem_stats(VkMemStats *s) {'''),
])

edit("vk_sync.c", [
    ('#include "vk.h"', '#include "vk.h"\n#include "vk_converted_staging.h"'),
    ('uint64_t vk_sync_issued(void) {',
     '''uint64_t vk_sync_handed_final_fence(void) { return __atomic_load_n(&queued_v, __ATOMIC_ACQUIRE); }

uint64_t vk_sync_issued(void) {'''),
])

edit("vk_astc.c", [
    ('#include "resource_core_vma.h"', '#include "resource_core_vma.h"\n#include "vk_converted_staging.h"'),
    ('static VkBuffer scratch_get(VkCtx *c, VkCommandBuffer cb, VkDeviceSize need, int *reused) {',
     '''static VkBuffer scratch_get(VkCtx *c, VkCommandBuffer cb, VkDeviceSize need, int *reused,
                           VkConversionRefusal *refusal) {
    if (refusal) *refusal = (VkConversionRefusal){.result = VK_NOT_READY, .required = 1};'''),
    ('        RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = bi.size == need};',
     '''        RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = bi.size == need,
                                .dependency = refusal ? &refusal->dependency : NULL};'''),
    ('''        if (r != VK_SUCCESS) {
            static volatile int32_t refused;''',
     '''        if (r != VK_SUCCESS) {
            if (refusal) refusal->result = r == VK_NOT_READY && admission == RC_ADMISSION_UNSUPPORTED ?
                VK_ERROR_FORMAT_NOT_SUPPORTED : r;
            static volatile int32_t refused;'''),
    ('    S.cb = cb, S.last_seq = sequence;',
     '    if (refusal) refusal->result = VK_SUCCESS;\n    S.cb = cb, S.last_seq = sequence;'),
    ('''int vk_astc_record(VkCommandBuffer cb, VkBuffer src, VkDeviceSize src_size, const VkAstcRegion *rg, int n, uint32_t bw,
                   uint32_t bh, int srgb, int bc, VkImage img, VkImageAspectFlags aspect, VkBuffer readback) {
    static volatile int32_t n_fail, n_unaligned;''',
     '''static int astc_record(VkCommandBuffer cb, VkBuffer src, VkDeviceSize src_size, const VkAstcRegion *rg, int n,
                       uint32_t bw, uint32_t bh, int srgb, int bc, VkImage img, VkImageAspectFlags aspect,
                       VkBuffer readback, VkConversionRefusal *refusal) {
    if (refusal) *refusal = (VkConversionRefusal){.result = VK_ERROR_FORMAT_NOT_SUPPORTED};
    static volatile int32_t n_fail, n_unaligned;'''),
    ('''    int reused;
    VkBuffer sb = scratch_get(c, cb, cap_in + cap_out + cap_bc, &reused);
    if (!sb) {''',
     '''    VkBuffer table_staging = VK_NULL_HANDLE;
    VmaAllocation table_allocation = NULL;
    uint8_t *table_bytes = NULL;
    if (refusal) {
        plat_mutex_lock_shared(&g_lock);
        int need_table = !G.tab_uploaded;
        plat_mutex_unlock_shared(&g_lock);
        // The active upload recorder serializes claims to first table use.
        if (need_table && !(table_bytes = vk_staging_conversion(TAB_SIZE, &table_staging, &table_allocation, refusal)))
            return -1;
    }
    int reused;
    VkBuffer sb = scratch_get(c, cb, cap_in + cap_out + cap_bc, &reused, refusal);
    if (!sb) {
        if (table_staging) vk_staging_conversion_finish(table_staging, table_allocation, TAB_SIZE, 0);'''),
    ('''        VkBuffer tb;
        uint8_t *p = vk_staging(TAB_SIZE, &tb, NULL);
        fill_tables(p);
        VkBufferCopy cp = {0, 0, TAB_SIZE};
        vkCmdCopyBuffer(cb, tb, tab, 1, &cp);
    }''',
     '''        VkBuffer tb = table_staging;
        uint8_t *p = table_bytes;
        if (!refusal) p = vk_staging(TAB_SIZE, &tb, NULL);
        if (!p) rt_fatal("vk: conversion table staging lost its recorder");
        fill_tables(p);
        VkBufferCopy cp = {0, 0, TAB_SIZE};
        vkCmdCopyBuffer(cb, tb, tab, 1, &cp);
    }
    if (table_staging) vk_staging_conversion_finish(table_staging, table_allocation, TAB_SIZE, need_tab);'''),
    ('''void vk_astc_release(void) {''',
     '''int vk_astc_record(VkCommandBuffer cb, VkBuffer src, VkDeviceSize src_size, const VkAstcRegion *rg, int n, uint32_t bw,
                   uint32_t bh, int srgb, int bc, VkImage img, VkImageAspectFlags aspect, VkBuffer readback) {
    return astc_record(cb, src, src_size, rg, n, bw, bh, srgb, bc, img, aspect, readback, NULL);
}

int vk_astc_record_conversion(VkCommandBuffer cb, VkBuffer src, VkDeviceSize src_size, const VkAstcRegion *rg,
                             int n, uint32_t bw, uint32_t bh, int srgb, int bc, VkImage img, VkImageAspectFlags aspect,
                             VkConversionRefusal *refusal) {
    return astc_record(cb, src, src_size, rg, n, bw, bh, srgb, bc, img, aspect, VK_NULL_HANDLE, refusal);
}

void vk_astc_release(void) {'''),
])

custody_reset = ""
if "cx->n_custody = 0;\n    int cpu_sample =" in (base / "vk_exec_draw.c").read_text(encoding="utf-8"):
    custody_reset = "    cx->n_custody = 0;\n"
edit("vk_exec_draw.c", [
    ('''typedef struct { VkCpuSampleRead read; uint32_t descriptor; } CpuDrawSample;''',
     '''typedef struct {
    VkCpuSampleRead read;
    VkDescSlot packed;
    uint64_t handle;
    uint32_t descriptor, set, binding;
    uint16_t type;
    uint8_t stage, slot, separate, bound;
} CpuDrawSample;'''),
    ('    uint32_t cpu_sample_count, cpu_sample_capacity;',
     '''    uint32_t cpu_sample_count, cpu_sample_capacity;
    int cpu_sample_canceled, cpu_sample_retry;'''),
    ('''static int feedback_bindings_current(const VkExec *ex, const GfxShader *fs) {''',
     '''static int cpu_sample_retry_active(const VkExec *ex) {
    const DrawCtx *draw = ex->dc;
    return draw->cpu_sample_retry && draw->cpu_sample_count &&
        !rc_registry_position_compare(draw->cpu_samples[0].read.position, vk_exec_resource_position());
}

static CpuDrawSample *cpu_sample_retry_input(const VkExec *ex, uint64_t handle, uint16_t type,
                                            int stage, int slot, int separate, const VkPipeBinding *binding) {
    DrawCtx *draw = ex->dc;
    if (!cpu_sample_retry_active(ex)) return NULL;
    for (uint32_t i = 0; i < draw->cpu_sample_count; i++) {
        CpuDrawSample *sample = &draw->cpu_samples[i];
        if (sample->handle != handle || sample->type != type || sample->stage != stage ||
            sample->slot != slot || sample->separate != separate) continue;
        if (binding && (sample->binding != binding->binding || sample->set != binding->set)) continue;
        return sample;
    }
    return NULL;
}

static int feedback_bindings_current(const VkExec *ex, const GfxShader *fs) {
    if (cpu_sample_retry_active(ex)) return 0;'''),
    ('''                if (vk_cpu_sample_feedback_disjoint_locked(NVN_HANDLE_TEX(h), res[r].type, ex)) {''',
     '''                const CpuDrawSample *retained = cpu_sample_retry_input(ex, h, res[r].type,
                    NVN_STAGE_FS, slot, res[r].separate, NULL);
                if (retained || vk_cpu_sample_feedback_disjoint_locked(NVN_HANDLE_TEX(h), res[r].type, ex)) {
                    // The captured BC image is private, read-only and cannot be a render attachment.
                    if (retained && in_fbl(ex, retained->read.image))
                        rt_fatal("vk: captured converted texture became a feedback attachment");'''),
    ('    cpu_sample_draw_release(cx);\n' + custody_reset + '    int cpu_sample =',
     '''    cpu_sample_draw_begin(ex);
    cx->cpu_sample_canceled = 0;
''' + custody_reset + '''
    int cpu_sample ='''),
    ('                        VkTextureSampleStatus status = cpu_sample_bind_locked(ex, b, h, nd + k, &o[k]);',
     '                        int status = cpu_sample_bind_locked(ex, b, h, slot, nd + k, &o[k]);'),
    ('''                        if (status == VK_TEXTURE_SAMPLE_UNAVAILABLE)
                            rt_fatal("vk: original CPU sample unavailable at slot %d", NVN_HANDLE_TEX(h));''',
     '''                        if (status == VK_CPU_SAMPLE_CANCELED) {
                            vk_texture_unlock();
                            cpu_sample_draw_release(cx);
                            cancel_unrecorded_writes(ex);
                            cx->pb_e = NULL;
                            cx->cpu_sample_canceled = 1;
                            PC_END(cx, prep_bind_start);
                            return;
                        }
                        if (status == VK_TEXTURE_SAMPLE_UNAVAILABLE)
                            rt_fatal("vk: original CPU sample unavailable at slot %d", NVN_HANDLE_TEX(h));'''),
    ('''    if (vk_texture_deferred()) return 0;   // a chunk's lookup waits for its turn: the op is replayed again
    if (fbl & ex->fb_dirty)''',
     '''    if (cx->cpu_sample_canceled) return 0;
    if (vk_texture_deferred()) return 0;   // a chunk's lookup waits for its turn: the op is replayed again
    if (fbl & ex->fb_dirty)'''),
    ('''        if (drawing) { cpu_sample_draw_release(ex->dc); cancel_unrecorded_writes(ex); } \\''',
     '''        if (drawing) { cpu_sample_draw_end_attempt(ex->dc); cancel_unrecorded_writes(ex); } \\'''),
    ('''    if (drawing) { cpu_sample_draw_release(ex->dc); cancel_unrecorded_writes(ex); }
    if (batch) rec_batch_end(batch);''',
     '''    if (drawing) { cpu_sample_draw_end_attempt(ex->dc); cancel_unrecorded_writes(ex); }
    if (batch) rec_batch_end(batch);'''),
])

edit("vk_cpu_sample_draw.inc", [
    ('''    if (info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS || vk_dlaa_swap_img ||''',
     '''    if (info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS) return 0;
    if (cpu_sample_retry_active(ex)) return 1;
    if (vk_dlaa_swap_img ||'''),
    ('''static void cpu_sample_draw_release(DrawCtx *draw) {
    if (!draw->cpu_sample_count) return;''',
     '''static void cpu_sample_draw_release(DrawCtx *draw) {
    draw->cpu_sample_retry = 0;
    if (!draw->cpu_sample_count) return;'''),
    ('''static VkTextureSampleStatus cpu_sample_bind_locked(VkExec *ex, const VkPipeBinding *binding, uint64_t handle,
    uint32_t descriptor, VkDescSlot *out) {
    if (!handle || !cpu_sample_binding(binding) || !cpu_sample_binding_disjoint_locked(ex, binding, handle))
        return VK_TEXTURE_SAMPLE_FALLBACK;''',
     '''void vk_exec_cpu_sample_retry_end(VkExec *ex) {
    if (ex->dc) cpu_sample_draw_release(ex->dc);
}

static void cpu_sample_draw_begin(VkExec *ex) {
    DrawCtx *draw = ex->dc;
    if (!cpu_sample_retry_active(ex)) cpu_sample_draw_release(draw);
    else for (uint32_t i = 0; i < draw->cpu_sample_count; i++) draw->cpu_samples[i].bound = 0;
}

static void cpu_sample_draw_end_attempt(DrawCtx *draw) {
    if (!draw->cpu_sample_count) return;
    if (!vk_texture_deferred()) {
        cpu_sample_draw_release(draw);
        return;
    }
    // Keep the committed converted reads until the original replay either issues or ends this operation.
    vk_texture_lock();
    uint32_t retained = 0;
    for (uint32_t i = 0; i < draw->cpu_sample_count; i++) {
        CpuDrawSample *sample = &draw->cpu_samples[i];
        if (sample->read.astc_policy) draw->cpu_samples[retained++] = *sample;
        else vk_cpu_sample_release_locked(&sample->read);
    }
    vk_texture_unlock();
    draw->cpu_sample_count = retained;
    draw->cpu_sample_retry = retained != 0;
}

static int cpu_sample_bind_locked(VkExec *ex, const VkPipeBinding *binding, uint64_t handle,
    int slot, uint32_t descriptor, VkDescSlot *out) {
    if (!handle || !cpu_sample_binding(binding)) return VK_TEXTURE_SAMPLE_FALLBACK;
    DrawCtx *draw = ex->dc;
    int stage = nvn_stage_of(binding->stage);
    CpuDrawSample *captured = cpu_sample_retry_input(ex, handle, binding->res->type, stage, slot,
                                                  binding->res->separate, binding);
    if (captured) {
        if (!vk_cpu_sample_recordable_locked(&captured->read) || in_fbl(ex, captured->read.image))
            rt_fatal("vk: replay lost its captured converted texture");
        captured->descriptor = descriptor;
        captured->bound = 1;
        captured->read.replayed = 1;
        draw->bind_images[descriptor] = captured->read.image;
        *out = captured->packed;
        return VK_TEXTURE_SAMPLE_READY;
    }
    if (!cpu_sample_binding_disjoint_locked(ex, binding, handle)) return VK_TEXTURE_SAMPLE_FALLBACK;'''),
    ('    VkTextureSampleStatus status = vk_cpu_sample_prepare_locked(NVN_HANDLE_TEX(handle), &sample, &read);',
     '    int status = vk_cpu_sample_prepare_locked(NVN_HANDLE_TEX(handle), &sample, &read);'),
    ('''    DrawCtx *draw = ex->dc;
    if (draw->cpu_sample_count == draw->cpu_sample_capacity) {''',
     '''    if (draw->cpu_sample_count == draw->cpu_sample_capacity) {'''),
    ('''    draw->cpu_samples[draw->cpu_sample_count++] = (CpuDrawSample){.read = read, .descriptor = descriptor};''',
     '''    draw->cpu_samples[draw->cpu_sample_count++] = (CpuDrawSample){.read = read, .packed = *out,
        .handle = handle, .descriptor = descriptor, .set = binding->set, .binding = binding->binding,
        .type = binding->res->type, .stage = stage, .slot = slot, .separate = binding->res->separate, .bound = 1};'''),
    ('''        recordable = draw->bind_images[binding->descriptor] == binding->read.image &&''',
     '''        recordable = binding->bound && draw->bind_images[binding->descriptor] == binding->read.image &&'''),
    ('''    enum { SINGLE_BLOCK, SINGLE_MIP, MULTI_MIP, ARRAY, CLASSES, PATHS = 3 };
    static const char *const class_names[] = {"single-block", "native-single-mip", "native-multi-mip", "native-array"};''',
     '''    enum { SINGLE_BLOCK, SINGLE_MIP, MULTI_MIP, ARRAY, ASTC_BC3, ASTC_BC1, CLASSES, PATHS = 3 };
    static const char *const class_names[] = {
        "single-block", "native-single-mip", "native-multi-mip", "native-array", "converted-astc", "converted-astc"
    };'''),
    ('        unsigned c = read->layers > 1 ? ARRAY : read->exact_block ? SINGLE_BLOCK : read->levels == 1 ? SINGLE_MIP : MULTI_MIP;',
     '''        unsigned c = read->conversion == 1 ? ASTC_BC3 : read->conversion == 2 ? ASTC_BC1 :
            read->layers > 1 ? ARRAY : read->exact_block ? SINGLE_BLOCK : read->levels == 1 ? SINGLE_MIP : MULTI_MIP;'''),
    ('                   "producer=clear capture=%s feedback=%s attachments=%u material=%s",',
     '''                   "producer=clear capture=%s feedback=%s attachments=%u material=%s "
                   "astc_block=%ux%u astc_srgb=%u conversion=%s conversion_policy=%u conversion_replay=%u",'''),
    ('                capture, read->feedback_bypassed ? "disjoint" : "inactive", read->attachments, material_paths[path]);',
     '''                capture, read->feedback_bypassed ? "disjoint" : "inactive", read->attachments, material_paths[path],
                read->astc_width, read->astc_height, read->astc_srgb,
                read->conversion == 1 ? "bc3" : read->conversion == 2 ? "bc1" : "none", read->astc_policy,
                read->replayed);'''),
])

edit("vk_exec.c", [
    ('#include "vk_dlaa.h"', '#include "vk_dlaa.h"\n\nvoid vk_exec_cpu_sample_retry_end(VkExec *);'),
    ('''            if (c->plan.nexec) exec_stats_step(&stats, step);
        }
        vk_exec_effects_recorded(g->effects[effect_index],0);''',
     '''            if (c->plan.nexec) exec_stats_step(&stats, step);
            vk_exec_cpu_sample_retry_end(ex);
        }
        vk_exec_effects_recorded(g->effects[effect_index],0);'''),
    ('''                if (vk_texture_deferred_take()) op_again(ex, h);''',
     '''                if (vk_texture_deferred_take()) {
                    op_again(ex, h);
                    vk_exec_cpu_sample_retry_end(ex);
                }'''),
    ('''            } else if (step) exec_step_run(ex, &plan, step);
            else op_one(ex, h);
            if (plan.nexec) exec_stats_step(&stats, step);''',
     '''            } else {
                if (step) exec_step_run(ex, &plan, step);
                else op_one(ex, h);
                if (vk_texture_deferred()) vk_exec_cpu_sample_retry_end(ex);
            }
            if (plan.nexec) exec_stats_step(&stats, step);'''),
])

files = sorted("runtime/" + p.name for p in lane.iterdir() if p.is_file())
(root / "lane.json").write_text(json.dumps({"files": files, "layout_changes": False}, indent=2) + "\n",
                                encoding="utf-8")
