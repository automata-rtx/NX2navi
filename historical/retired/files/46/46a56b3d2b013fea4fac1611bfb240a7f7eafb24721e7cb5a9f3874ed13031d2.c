
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <bcrypt.h>
enum { SPV_OP_ENTRY_POINT = 15, SPV_OP_TYPE_POINTER = 32, SPV_OP_CONSTANT = 43,
       SPV_OP_FUNCTION = 54, SPV_OP_VARIABLE = 59, SPV_OP_DECORATE = 71, SPV_DEC_BUILTIN = 11,
       SPV_DEC_BINDING = 33, SPV_DEC_DESCRIPTOR_SET = 34 };
enum { VK_POOL_TEX = 32768, VK_POOL_SAMP = 4096, VK_POOL_KINDS = 16 };
enum { VK_NATIVE_OUTPUT_NONE, VK_NATIVE_OUTPUT_P102 };
typedef struct { struct { struct { uint32_t maxCombinedClipAndCullDistances; } limits; } props; } VkCtx;
static VkCtx *vk_ctx(void) { return NULL; }
static unsigned vk_pool_kinds_used;
static const char *cfg_get(const char *name) { (void)name; return NULL; }
#define LOG_ONCE(...) ((void)0)
static void rt_sha256(const void *data, size_t size, uint8_t out[32]) {
    BCRYPT_ALG_HANDLE algo;
    assert(BCryptOpenAlgorithmProvider(&algo, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0);
    assert(BCryptHash(algo, NULL, 0, (PUCHAR)data, (ULONG)size, out, 32) == 0);
    assert(BCryptCloseAlgorithmProvider(algo, 0) == 0);
}
static uint32_t *spirv_fixup(const uint32_t *w, uint64_t n, uint64_t *out_n) {
    enum { OP_EXTENSION = 10, OP_CAPABILITY = 17, OP_MEMBER_NAME = 6, OP_EXECUTION_MODE = 16, OP_TYPE_ARRAY = 28,
           OP_TYPE_STRUCT = 30, OP_CONSTANT = 43, OP_MEMBER_DECORATE = 72, OP_ACCESS_CHAIN = 65, OP_IN_BOUNDS_ACCESS_CHAIN = 66,
           OP_BEGIN_INTERLOCK = 5364, OP_END_INTERLOCK = 5365, CAP_SAMPLE_INTERLOCK = 5363, CAP_PIXEL_INTERLOCK = 5378,
           CAP_RATE_INTERLOCK = 5372, BUILTIN_CLIP = 3, BUILTIN_CULL = 4 };
    if (n < 5) return NULL;
    uint32_t bound = w[3] < (1u << 22) ? w[3] : (1u << 22);
    uint32_t *val = calloc(bound, sizeof *val), *elem = calloc(bound, sizeof *elem), *len = calloc(bound, sizeof *len),
             *pointee = calloc(bound, sizeof *pointee), *var_type = calloc(bound, sizeof *var_type);
    uint32_t *o = NULL;
    int interlock_used = 0, interlock_declared = 0, cull_ok = 0;
    uint32_t cull_struct = 0, cull_member = 0, clip_member = ~0u, members = 0, member_types[8] = {0};
    if (!val || !elem || !len || !pointee || !var_type) goto out;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, l = w[i] >> 16;
        if (!l || i + l > n) goto out;
        const uint32_t *a = w + i + 1;
        if (op == OP_BEGIN_INTERLOCK || op == OP_END_INTERLOCK) interlock_used = 1;
        else if (op == OP_EXECUTION_MODE && l >= 3 && a[1] >= 5366 && a[1] <= 5371) interlock_used = 1;
        else if (op == OP_CAPABILITY && l >= 2 && (a[0] == CAP_PIXEL_INTERLOCK || a[0] == CAP_SAMPLE_INTERLOCK || a[0] == CAP_RATE_INTERLOCK))
            interlock_declared = 1;
        else if (op == OP_CONSTANT && l == 4 && a[1] < bound) val[a[1]] = a[2];
        else if (op == OP_TYPE_ARRAY && l >= 4 && a[0] < bound) elem[a[0]] = a[1], len[a[0]] = a[2] < bound ? val[a[2]] : 0;
        else if (op == SPV_OP_TYPE_POINTER && l >= 4 && a[0] < bound) pointee[a[0]] = a[2];
        else if (op == SPV_OP_VARIABLE && l >= 4 && a[1] < bound) var_type[a[1]] = a[0] < bound ? pointee[a[0]] : 0;
        else if (op == OP_MEMBER_DECORATE && l >= 5 && a[2] == SPV_DEC_BUILTIN && a[3] == BUILTIN_CULL) cull_struct = a[0], cull_member = a[1];
        else if (op == OP_MEMBER_DECORATE && l >= 5 && a[2] == SPV_DEC_BUILTIN && a[3] == BUILTIN_CLIP) clip_member = a[1];
        else if (op == OP_TYPE_STRUCT && cull_struct && a[0] == cull_struct && l >= 2) {
            members = l - 2;
            for (uint32_t m = 0; m < members && m < 8; m++) member_types[m] = a[1 + m];
        } else if ((op == OP_ACCESS_CHAIN || op == OP_IN_BOUNDS_ACCESS_CHAIN) && l >= 5 && cull_struct && a[2] < bound) {
            uint32_t t = var_type[a[2]], k = 3;
            if (t < bound && t && elem[t] == cull_struct) k = 4;   // arrayed per-vertex block
            if ((t == cull_struct || k == 4) && k + 1 < l && a[k] < bound && val[a[k]] == cull_member) cull_struct = 0;
        }
        i += l;
    }
    VkCtx *c = vk_ctx();
    uint32_t limit = c ? c->props.limits.maxCombinedClipAndCullDistances : 8;
    if (cull_struct && members && members <= 8 && cull_member == members - 1 && clip_member < members) {
        uint32_t clip_t = member_types[clip_member], cull_t = member_types[cull_member];
        uint32_t clip_n = clip_t < bound ? len[clip_t] : 0, cull_n = cull_t < bound ? len[cull_t] : 0;
        cull_ok = clip_n + cull_n > limit && clip_n <= limit;
    }
    int strip = interlock_declared && !interlock_used;
    if (!strip && !cull_ok) goto out;
    o = malloc(n * 4);
    if (!o) goto out;
    uint64_t on = 5;
    memcpy(o, w, 5 * 4);
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, l = w[i] >> 16;
        const uint32_t *a = w + i + 1;
        int drop = 0;
        if (strip && op == OP_CAPABILITY && (a[0] == CAP_PIXEL_INTERLOCK || a[0] == CAP_SAMPLE_INTERLOCK || a[0] == CAP_RATE_INTERLOCK)) drop = 1;
        if (strip && op == OP_EXTENSION && l >= 2 && !strncmp((const char *)a, "SPV_EXT_fragment_shader_interlock", (l - 1) * 4)) drop = 1;
        if (cull_ok && (op == OP_MEMBER_DECORATE || op == OP_MEMBER_NAME) && l >= 3 && a[0] == cull_struct && a[1] == cull_member) drop = 1;
        if (!drop) {
            memcpy(o + on, w + i, l * 4);
            if (cull_ok && op == OP_TYPE_STRUCT && a[0] == cull_struct) o[on] = (l - 1) << 16 | op;   // last member gone
            on += op == OP_TYPE_STRUCT && cull_ok && a[0] == cull_struct ? l - 1 : l;
        }
        i += l;
    }
    *out_n = on;
out:
    free(val), free(elem), free(len), free(pointee), free(var_type);
    return o;
}

static int uses_subgroup_ops(const uint32_t *w, uint64_t words) {
    for (uint64_t i = 5; i < words;) {
        uint32_t op = w[i] & 0xffff, n = w[i] >> 16;
        if (!n || i + n > words) return 0;
        if (op != 17) return 0;   // OpCapability; capabilities come first, stop at the first other instruction
        uint32_t cap = w[i + 1];
        if ((cap >= 61 && cap <= 68) || cap == 4423 || cap == 4431) return 1;   // NonUniform*, SubgroupBallotKHR, SubgroupVoteKHR
        i += n;
    }
    return 0;
}

static uint32_t *spirv_reconverge(const uint32_t *w, uint64_t n, uint64_t *out_n) {
    enum { OP_EXTENSION = 10, OP_EXECUTION_MODE = 16, OP_CAPABILITY = 17, MODE_MAXIMALLY_RECONVERGES = 6023 };
    static const char ext[] = "SPV_KHR_maximal_reconvergence";
    const uint32_t ext_words = (uint32_t)(sizeof ext + 3) / 4;   // the string with its terminating zero, padded
    if (n < 5 || !uses_subgroup_ops(w, n)) return NULL;
    uint64_t caps_end = 0, eps_end = 0;
    uint32_t eps[16], neps = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, l = w[i] >> 16;
        if (!l || i + l > n) return NULL;
        if (op == OP_CAPABILITY) caps_end = i + l;
        else if (op == SPV_OP_ENTRY_POINT && l >= 3) {
            if (neps == 16) return NULL;
            eps[neps++] = w[i + 2], eps_end = i + l;
        } else if (op == OP_EXECUTION_MODE && l >= 3 && w[i + 2] == MODE_MAXIMALLY_RECONVERGES) return NULL;
        else if (op == SPV_OP_FUNCTION) break;
        i += l;
    }
    if (!caps_end || !neps || eps_end < caps_end) return NULL;
    uint64_t on = n + 1 + ext_words + 3ull * neps;
    uint32_t *o = malloc(on * 4);
    if (!o) return NULL;
    uint64_t p = 0;
    memcpy(o, w, caps_end * 4), p = caps_end;
    o[p++] = (1 + ext_words) << 16 | OP_EXTENSION;
    memset(o + p, 0, ext_words * 4);
    memcpy(o + p, ext, sizeof ext), p += ext_words;
    memcpy(o + p, w + caps_end, (eps_end - caps_end) * 4), p += eps_end - caps_end;
    for (uint32_t k = 0; k < neps; k++) o[p++] = 3u << 16 | OP_EXECUTION_MODE, o[p++] = eps[k], o[p++] = MODE_MAXIMALLY_RECONVERGES;
    memcpy(o + p, w + eps_end, (n - eps_end) * 4), p += n - eps_end;
    *out_n = p;
    return o;
}

static uint32_t *spirv_pool_rebind(const uint32_t *w, uint64_t n) {
    enum { OP_TYPE_IMAGE = 25, OP_TYPE_SAMPLER = 26, OP_TYPE_ARRAY_ = 28 };
    uint32_t bound = n >= 5 && w[3] < (1u << 22) ? w[3] : 0;
    if (!bound) return NULL;
    int32_t *kind = malloc(bound * sizeof *kind);   // per id: image kind, 100 sampler, -1 other (types, then variables)
    uint32_t *cval = calloc(bound, sizeof *cval);
    if (!kind || !cval) return free(kind), free(cval), NULL;
    memset(kind, 0xff, bound * sizeof *kind);
    // Pool variables and their binding decorations are module declarations, all before the first function.
    int any = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n || op == SPV_OP_FUNCTION) break;
        if (op == OP_TYPE_IMAGE && len >= 9 && w[i + 1] < bound && w[i + 7] == 1) {   // sampled image
            uint32_t dim = w[i + 3], depth = w[i + 4], arrayed = w[i + 5], ms = w[i + 6];
            if (dim <= 3 && !ms) kind[w[i + 1]] = (int32_t)((depth == 1 ? 8 : 0) + dim * 2 + (arrayed ? 1 : 0));
        } else if (op == OP_TYPE_SAMPLER && len >= 2 && w[i + 1] < bound) {
            kind[w[i + 1]] = 100;
        } else if (op == SPV_OP_CONSTANT && len >= 4 && w[i + 2] < bound) {
            cval[w[i + 2]] = w[i + 3];
        } else if (op == OP_TYPE_ARRAY_ && len >= 4 && w[i + 1] < bound && w[i + 2] < bound && w[i + 3] < bound) {
            int32_t k = kind[w[i + 2]];
            uint32_t want = k == 100 ? VK_POOL_SAMP : VK_POOL_TEX;
            kind[w[i + 1]] = k >= 0 && cval[w[i + 3]] == want ? k + 1000 : -1;   // + 1000: a pool array
        } else if (op == SPV_OP_TYPE_POINTER && len >= 4 && w[i + 1] < bound && w[i + 3] < bound) {
            kind[w[i + 1]] = kind[w[i + 3]] >= 1000 ? kind[w[i + 3]] : -1;
        } else if (op == SPV_OP_VARIABLE && len >= 4 && w[i + 1] < bound && w[i + 2] < bound) {
            kind[w[i + 2]] = kind[w[i + 1]] >= 1000 ? kind[w[i + 1]] + 1000 : -1;   // + 2000: a pool variable
            if (kind[w[i + 2]] >= 2000) any = 1;
        }
        i += len;
    }
    uint32_t *o = NULL;
    if (any && (o = malloc(n * 4))) {
        memcpy(o, w, n * 4);
        uint32_t used = 0;
        for (uint64_t i = 5; i < n;) {
            uint32_t op = o[i] & 0xffff, len = o[i] >> 16;
            if (!len || i + len > n || op == SPV_OP_FUNCTION) break;
            if (op == SPV_OP_DECORATE && len >= 4 && o[i + 1] < bound && kind[o[i + 1]] >= 2000) {
                int32_t k = kind[o[i + 1]] - 2000;
                if (o[i + 2] == SPV_DEC_DESCRIPTOR_SET) o[i + 3] = 2;
                else if (o[i + 2] == SPV_DEC_BINDING) o[i + 3] = k == 100 ? VK_POOL_KINDS : (uint32_t)k;
                if (k != 100) used |= 1u << k;
            }
            i += len;
        }
        __atomic_fetch_or(&vk_pool_kinds_used, used, __ATOMIC_RELAXED);
    }
    free(kind), free(cval);
    return o;
}

static int fog_skip_block(const uint32_t *w, uint64_t n, uint64_t at, const uint64_t *def, uint32_t bound) {
    int writes = 0;
    for (uint64_t i = at + (w[at] >> 16); i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) return 0;
        if (op == 253) return writes == 5;              // OpReturn
        if (op == 248 || op == 249 || op == 250) return 0;   // OpLabel, OpBranch, OpBranchConditional
        if (op == 99) {                                 // OpImageWrite
            if (len < 4 || w[i + 3] >= bound || ++writes > 5) return 0;
            uint64_t c = def[w[i + 3]];
            if (!c || (w[c] & 0xffff) != 80 || w[c] >> 16 != 7) return 0;   // OpCompositeConstruct of four
            float v[4];
            for (int k = 0; k < 4; k++) {
                uint32_t id = w[c + 3 + k];
                uint64_t f = id < bound ? def[id] : 0;
                if (!f || (w[f] & 0xffff) != 43 || w[f] >> 16 != 4) return 0;   // OpConstant of one word
                memcpy(&v[k], &w[f + 3], 4);
            }
            if (writes == 5 ? !(v[0] > 0.0039f && v[0] < 0.0040f && v[1] == 0 && v[2] == 0 && v[3] == 0)
                            : !(v[0] == 0 && v[1] == 0 && v[2] == 0 && v[3] == 1)) return 0;
        }
        i += len;
    }
    return 0;
}

static uint32_t *spirv_fog_keep_froxels(const uint32_t *w, uint64_t n) {
    const char *e = cfg_get("NX2NAVI_FOG_CULL");
    if (n < 6 || (e && !strcmp(e, "1"))) return NULL;
    uint32_t bound = w[3];
    int writes = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t len = w[i] >> 16;
        if (!len || i + len > n) return NULL;
        writes += (w[i] & 0xffff) == 99;
        i += len;
    }
    if (writes < 5) return NULL;
    uint64_t *def = calloc(bound, sizeof *def);   // word of each id's definition, for the instructions looked at below
    if (!def) return NULL;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == 248 && len >= 2 && w[i + 1] < bound) def[w[i + 1]] = i;   // OpLabel
        else if ((op == 43 || op == 80 || op == 166 || op == 168 || op == 186) && len >= 3 && w[i + 2] < bound) def[w[i + 2]] = i;
        i += len;
    }
    uint64_t cmp = 0, prev = 0;
    int found = 0;
    for (uint64_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == 250 && len >= 4 && prev && (w[prev] & 0xffff) == 247 && w[prev + 1] == w[i + 3] && w[i + 1] < bound &&
            w[i + 3] < bound && def[w[i + 3]] && fog_skip_block(w, n, def[w[i + 3]], def, bound)) {   // OpSelectionMerge just before
            uint64_t c = def[w[i + 1]];
            for (int k = 0; c && (w[c] & 0xffff) == 166 && k < 2; k++) {                              // OpLogicalOr
                uint32_t a = w[c + 3 + k];
                uint64_t no = a < bound ? def[a] : 0;
                if (!no || (w[no] & 0xffff) != 168 || w[no + 3] >= bound) continue;                  // OpLogicalNot
                uint64_t gt = def[w[no + 3]];
                if (gt && (w[gt] & 0xffff) == 186) cmp = gt, found++;                                // OpFOrdGreaterThan
            }
        }
        prev = i;
        i += len;
    }
    free(def);
    uint32_t *o = found == 1 ? malloc(n * 4) : NULL;
    if (!o) return NULL;
    memcpy(o, w, n * 4);
    o[cmp + 4] = o[cmp + 3];
    LOG_ONCE("vk_pipeline: fog: froxels behind last frame's depth are computed too");
    return o;
}

static int native_output_module_recipe(const uint32_t *words, uint64_t count) {
    // The second exact module adds only the maximal-reconvergence declaration and execution mode.
    const char *expected;
    switch (count) {
    case 4402:
        expected = "fa814b778c27dfc371e02881b865a38c94b505b8b93825c969b045fbb5a28a73";
        break;
    case 4414:
        expected = "6128e8a21f988ecdf43c5e52af6d89b350991b7c5b807b43298dfdbbd8d1172d";
        break;
    default:
        return VK_NATIVE_OUTPUT_NONE;
    }
    static const char hex[] = "0123456789abcdef";
    uint8_t digest[32];
    rt_sha256(words, (size_t)count * sizeof *words, digest);
    for (size_t i = 0; i < sizeof digest; ++i)
        if (expected[i * 2] != hex[digest[i] >> 4] || expected[i * 2 + 1] != hex[digest[i] & 15])
            return VK_NATIVE_OUTPUT_NONE;
    return VK_NATIVE_OUTPUT_P102;
}
static uint32_t *read_words(const char *path, uint64_t *count) {
    FILE *f = fopen(path, "rb");
    assert(f && fseek(f, 0, SEEK_END) == 0);
    long length = ftell(f);
    assert(length > 20 && length % 4 == 0 && fseek(f, 0, SEEK_SET) == 0);
    uint32_t *words = malloc((size_t)length);
    assert(words && fread(words, 1, (size_t)length, f) == (size_t)length);
    fclose(f);
    *count = (uint64_t)length / 4;
    return words;
}
int main(int argc, char **argv) {
    assert(argc == 3);
    uint64_t raw_n, final_n, transformed_n = 0;
    uint32_t *raw = read_words(argv[1], &raw_n), *final = read_words(argv[2], &final_n);
    assert(native_output_module_recipe(raw, raw_n) == VK_NATIVE_OUTPUT_P102);
    assert(native_output_module_recipe(final, final_n) == VK_NATIVE_OUTPUT_P102);
    assert(!spirv_fog_keep_froxels(raw, raw_n));
    assert(!spirv_fixup(raw, raw_n, &transformed_n));
    assert(!spirv_pool_rebind(raw, raw_n));
    uint32_t *transformed = spirv_reconverge(raw, raw_n, &transformed_n);
    assert(transformed && transformed_n == final_n);
    assert(!memcmp(transformed, final, final_n * sizeof *final));
    assert(native_output_module_recipe(transformed, transformed_n) == VK_NATIVE_OUTPUT_P102);
    raw[raw_n - 3] ^= 1;
    final[final_n - 3] ^= 1;
    assert(native_output_module_recipe(raw, raw_n) == VK_NATIVE_OUTPUT_NONE);
    assert(native_output_module_recipe(final, final_n) == VK_NATIVE_OUTPUT_NONE);
    assert(native_output_module_recipe(transformed, transformed_n - 1) == VK_NATIVE_OUTPUT_NONE);
    free(transformed);
    free(final);
    free(raw);
    puts("Exact translated+reconverged bytes, runtime transformation and one-word mutations verified");
    return 0;
}
