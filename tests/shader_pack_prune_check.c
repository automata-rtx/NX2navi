// Run in an empty temporary directory. Only synthetic pack keys and payloads are used.
// Link this with platform/common.c, the native platform implementation and libzstd.
#include <assert.h>
#include "../runtime/gfx_shader.c"

// Other renderer paths share the translation unit. Entering one is a test failure.
void rt_fatal(const char *fmt, ...) { abort(); }
void rt_sha256(const void *p, size_t n, uint8_t out[32]) { abort(); }
int kern_core_away(void) { abort(); }
void kern_core_back(int *away) { abort(); }
uint64_t perf_begin(void) { abort(); }
void perf_end(int kind, uint64_t t0) { abort(); }
int rt_knob(const char *name, const char *def) { abort(); }
const char *cfg_get(const char *name) { abort(); }
int cfg_bool(const char *name) { abort(); }
void vk_hdr_shader_swap(uint32_t **spirv, uint64_t *words) { abort(); }
int gfx_shader_guess_refine(const GfxShader *s, int st, const GfxShaderAnswers *a, GfxShaderAnswers *out) { abort(); }
const int rt_nvn_api_version[2] = {0};

void rt_log(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
}

int main(void) {
    strcpy(cache_dir, ".");
    const char payload[] = "abDROPuvwxyz";
    const uint32_t count = 5, flags = 3;
    const uint64_t data_at = 16 + count * sizeof(PackEnt);
    PackEnt entries[] = {
        {{1}, PACK_SPV, 6, data_at + 6},
        {{2}, PACK_SPV, 4, data_at + 2},
        {{3}, PACK_SPV, 6, data_at + 6},
        {{4}, PACK_RES, 2, data_at},
        {{5}, PACK_IN,  6, data_at + 6},
    };
    uint8_t head[16] = "TKSPACK1";
    memcpy(head + 8, &count, 4);
    memcpy(head + 12, &flags, 4);
    FILE *f = fopen("shader-cache.pack", "wbx");
    assert(f && fwrite(head, sizeof head, 1, f) == 1 && fwrite(entries, sizeof entries, 1, f) == 1);
    assert(fwrite(payload, sizeof payload - 1, 1, f) == 1 && !fclose(f));
    pack_open();
    assert(pack_n == count && pack_flags == flags);
    PackDrop dropped = {PACK_SPV, {2}};
    Drops d = {.v = &dropped, .n = 1};
    assert(carry_repack(&d));
    PlatFileId source;
    uint64_t size = 0;
    assert(plat_file_id(pack_file, &source) && pruned_of(&source, &size));
    assert(size == 16 + 4 * sizeof(PackEnt) + 8 + PACK_TRAILER);
    plat_file_close(pack_file);
    free(pack_ix);
    pack_file = NULL;
    pack_ix = NULL;
    pack_n = pack_flags = 0;
    pack_swap_pruned();
    pack_open();
    assert(pack_n == 4 && pack_flags == flags && !pack_find(PACK_SPV, dropped.name));
    const uint8_t names[] = {1, 3, 4, 5};
    for (size_t i = 0; i < 4; i++) {
        const PackEnt *e = &pack_ix[i];
        assert(e->name[0] == names[i]);
        uint64_t n = 0;
        uint8_t *bytes = pack_read(e->kind, e->name, &n);
        assert(bytes && n == (i == 2 ? 2 : 6));
        assert(!memcmp(bytes, i == 2 ? "ab" : "uvwxyz", (size_t)n));
        if (i != 2) assert(e->offset == pack_ix[0].offset);
        free(bytes);
    }
    plat_file_close(pack_file);
    free(pack_ix);
    return 0;
}
