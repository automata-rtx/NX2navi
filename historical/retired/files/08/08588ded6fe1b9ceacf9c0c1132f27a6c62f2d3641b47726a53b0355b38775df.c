
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sha256.h"
static int rt_nvn_api_version[] = {200};
static uint64_t tick;
static uint64_t kern_now_ns(void) { return ++tick; }
static void rt_fatal(const char *s) { fprintf(stderr, "%s\n", s); abort(); }
static struct { uint64_t frames; } gfx_counters;
typedef struct { uint32_t format,width,height,depth,target,samples,swizzle_r,swizzle_g,swizzle_b,swizzle_a; } nvn_texdesc;
typedef struct {
    struct { uint64_t addr; uint8_t other[16]; } key;
    struct { nvn_texdesc d; } t;
    struct { uint32_t levels,layers,skip,gpu_owned,mirrored; } pub;
    struct { uint32_t vk; } f;
    uint64_t bytes,tid_id,tid_bytes;
    uint32_t n_up;
    int gpu_dirty,sfill,bound_to,overwritten,superseded;
    uint8_t tid_hash[32],tid_valid;
    const char *tid_status;
} Tex;
static int gob_nvn2(void) {
    static int v = -1;
    if (v < 0) v = rt_nvn_api_version[0] >= 200;
    return v;
}

static uint32_t gob_off(uint32_t x, uint32_t y) {
    if (gob_nvn2()) return (x % 64 / 32) * 256 + (y % 8 / 4) * 128 + (x % 32 / 16) * 64 + (y % 4) * 16 + x % 16;
    return (x % 64 / 32) * 256 + (y % 8 / 2) * 64 + (x % 32 / 16) * 32 + (y % 2) * 16 + x % 16;
}

uint64_t nvn_bl_offset(uint32_t x, uint32_t y, uint32_t z, uint32_t row_bytes, uint32_t rows, unsigned th, unsigned td) {
    uint32_t bh = 1u << th, bd = 1u << td;
    uint64_t gobs_x = (row_bytes + 63) / 64, blocks_y = (rows + 8 * bh - 1) / (8 * bh);
    uint64_t block = 512ull * bh * bd;                                  // bytes in one block
    return (z / bd) * gobs_x * blocks_y * block                        // which block layer (along depth)
         + (y / (8 * bh)) * gobs_x * block                             // which block row
         + (x / 64) * block                                            // which block column
         + ((z % bd) * bh + (y % (8 * bh)) / 8) * 512ull               // which GOB within the block
         + gob_off(x, y);
}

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
static void tid_invalidate(Tex *e, const char *why) {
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

static Tex make_tex(uint64_t address) {
    Tex e={0};e.key.addr=address;e.t.d=(nvn_texdesc){.format=123,.width=19,.height=13,.depth=2,.target=2};
    e.pub.levels=e.pub.layers=e.pub.mirrored=1;e.bytes=4096;e.f.vk=137;return e;
}
static void hash_tex(Tex *e,const uint8_t *p,int linear,int level,int partial,int success) {
    TidUpload t=tid_begin(e,partial,1);
    tid_region(&t,p,linear?640:4096,(uint32_t)level,0,19,13,2,4,4,16,!linear,1,1);
    tid_finish(e,&t,success);
}
int main(void) {
    tid_init_done=1;tid_file=tmpfile();assert(tid_file);
    uint8_t a[4096],b[4096],linear[640];memset(a,0xa5,sizeof a);memset(b,0x5a,sizeof b);
    for(unsigned z=0;z<2;z++)for(unsigned y=0;y<4;y++)for(unsigned x=0;x<80;x++) {
        unsigned i=(z*4+y)*80+x;uint8_t v=(uint8_t)(i*37+11);
        uint64_t at=nvn_bl_offset(x,y,z,80,4,1,1);assert(at<sizeof a);
        a[at]=b[at]=linear[i]=v;
    }
    Tex x=make_tex(0x10000),y=make_tex(0x90000),z=make_tex(0x200000);
    hash_tex(&x,a,0,0,0,1);hash_tex(&y,b,0,0,0,1);hash_tex(&z,linear,1,0,0,1);
    assert(x.tid_valid&&y.tid_valid&&z.tid_valid);
    assert(!memcmp(x.tid_hash,y.tid_hash,32)&&!memcmp(x.tid_hash,z.tid_hash,32));
    assert(x.tid_bytes==640&&y.tid_bytes==640);
    b[nvn_bl_offset(17,2,1,80,4,1,1)]^=1;
    hash_tex(&y,b,0,0,0,1);assert(memcmp(x.tid_hash,y.tid_hash,32));
    hash_tex(&y,a,0,1,0,1);assert(memcmp(x.tid_hash,y.tid_hash,32));
    y.t.d.swizzle_r=2;hash_tex(&y,a,0,0,0,1);assert(memcmp(x.tid_hash,y.tid_hash,32));
    y=make_tex(2);hash_tex(&y,a,0,0,1,1);assert(!y.tid_valid&&!strcmp(y.tid_status,"partial_upload"));
    hash_tex(&y,a,0,0,0,0);assert(!y.tid_valid&&!strcmp(y.tid_status,"upload_failed_or_unhandled"));
    y.pub.gpu_owned=1;hash_tex(&y,a,0,0,0,1);assert(!y.tid_valid);
    tid_invalidate(&x,"WriteTexels_image_update");assert(!x.tid_valid);
    y=make_tex(2);TidUpload t=tid_begin(&y,0,2);tid_region(&t,linear,sizeof linear,0,0,19,13,2,4,4,16,0,0,0);
    tid_finish(&y,&t,1);assert(!y.tid_valid&&!strcmp(y.tid_status,"incomplete_regions"));
    tid_close();puts("identity canonical content/address/padding/channel/mip/invalid coverage: passed");
    return 0;
}
