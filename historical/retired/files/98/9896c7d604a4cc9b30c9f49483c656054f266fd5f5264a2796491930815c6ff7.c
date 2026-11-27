#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define VK_POOL_TEX 32768
#define VK_POOL_SAMP 4096
#define VK_POOL_KINDS 16
#define SPV_OP_FUNCTION 54
#define SPV_OP_CONSTANT 43
#define SPV_OP_TYPE_POINTER 32
#define SPV_OP_VARIABLE 59
#define SPV_OP_DECORATE 71
#define SPV_DEC_DESCRIPTOR_SET 34
#define SPV_DEC_BINDING 33
static uint32_t vk_pool_kinds_used;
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

#include "offline_sampler_reachability.c"
__declspec(dllexport) int rebound(const uint32_t *w, uint64_t n) { uint32_t *p=spirv_pool_rebind(w,n); if (!p) return 0; int pass=sampler_observed_module_uses(p,n); free(p); return pass; }
