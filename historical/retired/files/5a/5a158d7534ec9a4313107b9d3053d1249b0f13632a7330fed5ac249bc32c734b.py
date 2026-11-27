"""Private diagnostic overlay. Never apply to a tracked production source file."""
from pathlib import Path

HELPER = r'''
// Private diagnostic identity observer. Hashes the actual stable upload copies, never guest memory.
static FILE *tid_file;
static int tid_init_done;
static uint64_t tid_next, tid_sequence;
static char tid_iobuf[1 << 20];
static void tid_close(void) { if (tid_file) { fflush(tid_file); fclose(tid_file); tid_file = NULL; } }
static int tid_on(void) {
    if (!tid_init_done) {
        tid_init_done = 1;
        const char *p = getenv("NX2NAVI_TEXTURE_IDENTITY");
        if (p && *p) {
            tid_file = fopen(p, "wb");
            if (!tid_file) rt_fatal("texture identity diagnostic output could not be opened");
            setvbuf(tid_file, tid_iobuf, _IOFBF, sizeof tid_iobuf);
            fputs("sequence\tframe\tevent\tentry\taddr\tkey_hash\tformat\twidth\theight\tdepth\tlevels\tlayers\tskip\tvk_format\tallocation_bytes\tn_up\tgpu_owned\tvalid\tstatus\tsha256\thashed_bytes\tdetail\tupload_including_identity_us\tidentity_cpu_us\tupload_without_identity_us\n", tid_file);
            atexit(tid_close);
        }
    }
    return tid_file != NULL;
}
static void tid_event(Tex *e, const char *event, uint32_t detail, uint64_t upload_us, uint64_t identity_us);
static void tid_invalidate(Tex *e, const char *why) {
    if (e->tid_valid) tid_event(e, "invalidate", 0, 0, 0);
    e->tid_valid = 0;
    e->tid_status = why;
}
static void tid_event(Tex *e, const char *event, uint32_t detail, uint64_t upload_us, uint64_t identity_us) {
    if (!tid_on()) return;
    if (!e->tid_id) e->tid_id = ++tid_next;
    uint64_t kh = 0xcbf29ce484222325ull;
    const uint8_t *kb = (const uint8_t *)&e->key;
    for (size_t i = 0; i < sizeof e->key; ++i) kh = (kh ^ kb[i]) * 0x100000001b3ull;
    char hex[65];
    for (int i = 0; i < 32; ++i) sprintf(hex + 2 * i, "%02x", e->tid_hash[i]);
    hex[64] = 0;
    int valid = e->tid_valid && !e->pub.gpu_owned && !e->gpu_dirty && !e->sfill &&
                !e->bound_to && !e->overwritten && !e->superseded;
    const char *status = e->tid_valid && !valid ? "alias_or_gpu_content_unknown" :
                         e->tid_status ? e->tid_status : "not_uploaded";
    fprintf(tid_file, "%llu\t%llu\t%s\t%llu\t0x%llx\t%016llx\t0x%x\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%llu\t%u\t%u\t%u\t%s\t%s\t%llu\t%u\t%llu\t%llu\t%llu\n",
        (unsigned long long)++tid_sequence,
        (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), event,
        (unsigned long long)e->tid_id, (unsigned long long)e->key.addr, (unsigned long long)kh,
        (unsigned)e->t.d.format, e->t.d.width, e->t.d.height, e->t.d.depth,
        e->pub.levels, e->pub.layers, e->pub.skip, (unsigned)e->f.vk,
        (unsigned long long)e->bytes, e->n_up, e->pub.gpu_owned, valid,
        status, valid ? hex : "-",
        (unsigned long long)e->tid_bytes, detail, (unsigned long long)upload_us,
        (unsigned long long)identity_us, (unsigned long long)(upload_us > identity_us ? upload_us - identity_us : 0));
}
typedef struct { Sha256 sha; uint64_t bytes, ns; uint32_t regions, expected; int active, valid; const char *why; } TidUpload;
static void tid_words(Sha256 *s, const uint32_t *words, size_t n) {
    // Explicit little-endian serialization, independent of structure padding.
    for (size_t i = 0; i < n; ++i) {
        uint8_t b[4] = {(uint8_t)words[i], (uint8_t)(words[i] >> 8), (uint8_t)(words[i] >> 16), (uint8_t)(words[i] >> 24)};
        sha256_update(s, b, sizeof b);
    }
}
static TidUpload tid_begin(Tex *e, int partial, uint32_t expected) {
    TidUpload t = {0};
    if (!tid_on()) return t;
    uint64_t now = kern_now_ns();
    t.active = 1; t.valid = !partial && e->pub.mirrored && !e->pub.gpu_owned && !e->sfill;
    t.why = partial ? "partial_upload" : t.valid ? "complete_staged_source" : "non_cpu_or_split_content";
    t.expected = expected;
    tid_invalidate(e, t.why);
    sha256_init(&t.sha);
    const nvn_texdesc *d = &e->t.d;
    uint32_t meta[] = {1, (uint32_t)d->format, d->width, d->height, d->depth,
        (uint32_t)d->target, (uint32_t)d->samples, e->pub.levels, e->pub.layers, e->pub.skip,
        (uint32_t)d->swizzle_r, (uint32_t)d->swizzle_g, (uint32_t)d->swizzle_b, (uint32_t)d->swizzle_a};
    tid_words(&t.sha, meta, sizeof meta / sizeof meta[0]);
    t.ns += kern_now_ns() - now;
    return t;
}
static void tid_region(TidUpload *t, const uint8_t *src, uint64_t available,
                       uint32_t level, uint32_t layer, uint32_t w, uint32_t h, uint32_t slices,
                       uint32_t bw, uint32_t bh, uint32_t bpb, int bl, unsigned th, unsigned td) {
    if (!t->active || !t->valid) return;
    uint64_t now = kern_now_ns();
    if (!bw || !bh || !bpb) {
        t->valid = 0; t->why = "unsupported_format"; t->ns += kern_now_ns() - now; return;
    }
    uint64_t row64 = ((uint64_t)w + bw - 1) / bw * bpb;
    uint64_t rows64 = ((uint64_t)h + bh - 1) / bh;
    if (row64 > UINT32_MAX || rows64 > UINT32_MAX) {
        t->valid = 0; t->why = "unsupported_geometry"; t->ns += kern_now_ns() - now; return;
    }
    uint32_t row = (uint32_t)row64, rows = (uint32_t)rows64;
    uint32_t meta[] = {level, layer, w, h, slices, bw, bh, bpb};
    tid_words(&t->sha, meta, sizeof meta / sizeof meta[0]);
    if (!bl) {
        uint64_t bytes = row64 * rows * slices;
        if (bytes > available) { t->valid = 0; t->why = "staging_bounds"; }
        else { sha256_update(&t->sha, src, (size_t)bytes); t->bytes += bytes; }
    } else {
        uint8_t scratch[65536];
        for (uint32_t z = 0; z < slices && t->valid; ++z)
            for (uint32_t y = 0; y < rows && t->valid; ++y)
                for (uint32_t x0 = 0; x0 < row && t->valid;) {
                    uint32_t n = row - x0 < sizeof scratch ? row - x0 : sizeof scratch;
                    for (uint32_t x = 0; x < n;) {
                        uint32_t span = 16 - (x0 + x) % 16;
                        if (span > n - x) span = n - x;
                        uint64_t at = nvn_bl_offset(x0 + x, y, z, row, rows, th, td);
                        if (at > available || span > available - at) { t->valid = 0; t->why = "staging_bounds"; break; }
                        memcpy(scratch + x, src + at, span); x += span;
                    }
                    if (t->valid) { sha256_update(&t->sha, scratch, n); t->bytes += n; }
                    x0 += n;
                }
    }
    t->regions++;
    t->ns += kern_now_ns() - now;
}
static void tid_finish(Tex *e, TidUpload *t, int success) {
    if (!t->active) return;
    uint64_t now = kern_now_ns();
    if (!success) { t->valid = 0; t->why = "upload_failed_or_unhandled"; }
    if (t->valid && t->regions != t->expected) { t->valid = 0; t->why = "incomplete_regions"; }
    e->tid_valid = t->valid;
    e->tid_status = t->why;
    e->tid_bytes = t->bytes;
    if (t->valid) sha256_final(&t->sha, e->tid_hash);
    t->ns += kern_now_ns() - now;
}
'''

def replace_once(source, old, new):
    count = source.count(old)
    if count != 1:
        raise ValueError(f"Identity overlay expected one anchor, got {count}: {old[:90]!r}")
    return source.replace(old, new, 1)

def apply(source: str) -> str:
    source = source.replace('\r\n', '\n')
    if 'Private diagnostic identity observer' in source:
        raise ValueError('Identity overlay already applied')
    source = replace_once(source, '#include "prof.h"', '#include "prof.h"\n#include "sha256.h"')
    source = replace_once(source, '    uint8_t chash_ok;             // chash holds it',
        '    uint8_t chash_ok;             // chash holds it\n'
        '    uint64_t tid_id, tid_bytes;\n    uint8_t tid_hash[32], tid_valid;\n    const char *tid_status;')
    source = replace_once(source, '} Tex;', '} Tex;\n' + HELPER)
    source = replace_once(source,
        'static void flight_ev(const Tex *e, int kind, uint32_t detail, uint32_t us) {\n',
        'static void flight_ev(const Tex *e, int kind, uint32_t detail, uint32_t us) {\n'
        '    if (kind == FLIGHT_TEX_NEW || kind == FLIGHT_TEX_DROP ||\n'
        '        (e->tid_valid && (kind == FLIGHT_TEX_RELEASE || kind == FLIGHT_TEX_TAKEBACK)))\n'
        '        tid_event((Tex *)e, kind == FLIGHT_TEX_NEW ? "new" : kind == FLIGHT_TEX_DROP ? "drop" :\n'
        '                  kind == FLIGHT_TEX_RELEASE ? "release" : "takeback", detail, 0, 0);\n')
    # Conservative invalidation for every pre-existing image-content uncertainty marker.
    source = source.replace('e->chash_ok = 0;', 'e->chash_ok = 0; tid_invalidate(e, "content_changed_or_unknown");')
    source = replace_once(source, 'static void upload(Tex *e, const VkDirtyPages *dirty, int tracked) {',
        'static void upload(Tex *e, const VkDirtyPages *dirty, int tracked) {\n    tid_invalidate(e, "upload_incomplete");')
    source = replace_once(source, 'static void start_at(Tex *e, const TexKey *k, int taken_back) {',
        'static void start_at(Tex *e, const TexKey *k, int taken_back) {\n    tid_invalidate(e, "alias_start_or_restart");')
    source = replace_once(source, '    e->had |= HAD_TEXELS, e->sfill = 0;',
        '    tid_invalidate(e, "WriteTexels_image_update");\n    e->had |= HAD_TEXELS, e->sfill = 0;')
    source = replace_once(source,
        '    // A CPU decode or copy stages at most UPLOAD_PART bytes per staging buffer',
        '    TidUpload tid = tid_begin(e, partial, all_regions);\n'
        '    // A CPU decode or copy stages at most UPLOAD_PART bytes per staging buffer')
    source = replace_once(source,
        '        for (k = k0; k < k1 && !gdsw; k++) {   // the decodes, from the copies',
        r'''        // The source mapping is already released. Only the stable private staging copies are examined.
        if (tid.active && tid.valid) {
            if (!held) { tid.valid = 0; tid.why = "unmapped_source_zero_fill"; }
            else if (gdsw) {
                for (uint32_t j = 0; j < n && tid.valid; ++j) {
                    const VkAstcRegion *a = &ar[j];
                    if (a->src > size) { tid.valid = 0; tid.why = "staging_bounds"; break; }
                    tid_region(&tid, stg + a->src, size - a->src, a->level + sk, a->layer,
                               a->w, a->h, a->slices, (uint32_t)bw, (uint32_t)bh, (uint32_t)bpb,
                               a->bl, a->th, a->td);
                }
            } else {
                for (uint32_t j = k0; j < k1 && tid.valid; ++j) {
                    const VkBufferImageCopy *r = &rg[j];
                    uint64_t raw = ((uint64_t)r->imageExtent.width + bw - 1) / bw * bpb *
                                   ((r->imageExtent.height + bh - 1) / bh) * r->imageExtent.depth;
                    const uint8_t *data = tmps[j - k0] ? tmps[j - k0] : stg + r->bufferOffset;
                    tid_region(&tid, data, raw, r->imageSubresource.mipLevel + sk, r->imageSubresource.baseArrayLayer,
                               r->imageExtent.width, r->imageExtent.height, r->imageExtent.depth,
                               (uint32_t)bw, (uint32_t)bh, (uint32_t)bpb, 0, 0, 0);
                }
            }
        }
        for (k = k0; k < k1 && !gdsw; k++) {   // the decodes, from the copies''')
    source = replace_once(source,
        '                memset(tmp ? tmp : dst, 0, raw);\n            }\n        }\n        if (held)',
        '                memset(tmp ? tmp : dst, 0, raw);\n'
        '                tid.valid = 0; tid.why = "unsupported_layout_zero_fill";\n'
        '            }\n        }\n        if (held)')
    source = replace_once(source, '    uint64_t dt = kern_now_ns() - u0;\n    if (e->uploaded)',
        '    tid_finish(e, &tid, !no_mem && (!agpu || checked > 0));\n'
        '    uint64_t dt = kern_now_ns() - u0;\n'
        '    tid_event(e, e->uploaded ? "reup" : "up", e->wt_n, dt / 1000, tid.ns / 1000);\n'
        '    if (e->uploaded)')
    return source

if __name__ == '__main__':
    import argparse
    p = argparse.ArgumentParser(); p.add_argument('source'); p.add_argument('output')
    a = p.parse_args()
    Path(a.output).write_text(apply(Path(a.source).read_text()))
