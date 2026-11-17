// Add a private attachment export to the original material. Its discard, depth test and
// raster coverage then apply to the motion sample as well. A later opaque material
// without object history writes zero to invalidate an earlier surface at equal depth.
static uint32_t *motion_material_code(const uint32_t *w, size_t n, int previous, unsigned target, uint32_t stamp, size_t *words) {
    if (!w || n < 5 || w[0] != 0x07230203) return NULL;
    uint32_t entry = 0, scalar = 0, vec = 0, pin = 0, pout = 0, coord = 0, function = 0;
    size_t annotate = 0, globals = 0, returns = 0;
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t *p = w + i;
        unsigned len = p[0] >> 16, op = p[0] & 65535;
        if (!len || len > n - i) return NULL;
        if (op == OpEntryPoint) {
            if (len < 4 || entry || p[1] != 4) return NULL;
            entry = p[2];
        }
        if (op == OpDecorate && !annotate) annotate = i;
        if (op == OpDecorate && len == 4 && p[2] == 11 && p[3] == 15) coord = p[1];
        if (op == OpTypeFloat && len == 3 && p[2] == 32) scalar = p[1];
        if (op == OpTypeVector && len == 4 && p[2] == scalar && p[3] == 4) vec = p[1];
        if (op == OpTypePointer && len == 4 && p[3] == vec) {
            if (p[2] == 1) pin = p[1];
            if (p[2] == Output) pout = p[1];
        }
        if (op == OpFunction && len == 5) {
            if (!globals) globals = i;
            function = p[2];
        }
        if (op == OpReturn && function == entry) returns++;
    }
    if (!entry || !annotate || !globals || !returns || !scalar || !vec) return NULL;
    uint32_t *code = malloc((n + 88 + 34 * returns) * sizeof *code);
    if (!code) return NULL;
    uint32_t id = w[3], out = id++, in = id++, z = id++, tag = id++, invalid = id++;
    int new_in = !pin, new_out = !pout, new_coord = !coord;
    if (!pin) pin = id++;
    if (!pout) pout = id++;
    if (!coord) coord = id++;
    size_t k = 5;
    memcpy(code, w, k * sizeof *w);
#define MV_OP(op, ...) do { const uint32_t a[] = {__VA_ARGS__}; \
    code[k++] = (1 + sizeof a / sizeof *a) << 16 | (op); memcpy(code + k, a, sizeof a); k += sizeof a / sizeof *a; } while (0)
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        unsigned op = w[i] & 65535, len = w[i] >> 16;
        if (i == annotate) {
            MV_OP(OpDecorate, out, Location, target);
            if (previous >= 0) {
                MV_OP(OpDecorate, in, Location, previous);
                if (new_coord) MV_OP(OpDecorate, coord, 11, 15);
            }
        }
        if (i == globals) {
            if (new_out) MV_OP(OpTypePointer, pout, Output, vec);
            if (previous >= 0 && new_in) MV_OP(OpTypePointer, pin, 1, vec);
            if (previous < 0) {
                MV_OP(OpConstant, scalar, z, 0);
                MV_OP(OpConstant, scalar, tag, stamp);
                MV_OP(44, vec, invalid, z, z, z, tag);
            } else {
                MV_OP(OpVariable, pin, in, 1);
                if (new_coord) MV_OP(OpVariable, pin, coord, 1);
            }
            MV_OP(OpVariable, pout, out, Output);
        }
        if (op == OpFunction) function = w[i + 2];
        if (op == OpReturn && function == entry) {
            uint32_t value = invalid;
            if (previous >= 0) {
                uint32_t clip = id++, frag = id++, depth = id++;
                value = id++;
                MV_OP(OpLoad, vec, clip, in);
                MV_OP(OpLoad, vec, frag, coord);
                MV_OP(OpCompositeExtract, scalar, depth, frag, 2);
                MV_OP(82, vec, value, depth, clip, 2);
            }
            MV_OP(OpStore, out, value);
        }
        memcpy(code + k, w + i, len * sizeof *code);
        if (op == OpEntryPoint) code[k] += (1u + (previous >= 0 ? 1u + new_coord : 0u)) << 16;
        k += len;
        if (op == OpEntryPoint) {
            code[k++] = out;
            if (previous >= 0) {
                code[k++] = in;
                if (new_coord) code[k++] = coord;
            }
        }
    }
#undef MV_OP
    code[3] = id;
    *words = k;
    return code;
}

const GfxShader *vk_motion_material(const GfxShader *fs, int previous, unsigned target) {
    if (!fs || previous < -1 || previous >= 32 || target >= 8 || (gfx_shader_outputs(fs, NULL) & (1u << target)) ||
        (previous >= 0 && (gfx_shader_inputs(fs, NULL) & (1u << previous)))) return NULL;
    typedef struct Material {
        const GfxShader *fs, *variant;
        int previous;
        unsigned target;
        struct Material *next;
    } Material;
    static Material *table[256];
    static PlatMutex lock = PLAT_MUTEX_INIT;
    unsigned index = ((uintptr_t)fs >> 4) & 255;
    static __thread Material *recent[64];
    unsigned slot = (index + target * 13u + (unsigned)(previous + 1)) & 63;
    Material *hit = recent[slot];
    if (hit && hit->fs == fs && hit->previous == previous && hit->target == target) return hit->variant;
    plat_mutex_lock(&lock);
    Material *m = table[index];
    while (m && (m->fs != fs || m->previous != previous || m->target != target)) m = m->next;
    if (!m && (m = malloc(sizeof *m))) {
        uint64_t n;
        size_t words;
        const uint32_t *spv = gfx_shader_spirv(fs, &n);
        uint32_t stamp = 0xbf800000u;  // An invalid sample has negative W. Its mantissa identifies the material in traces.
        uint32_t key;
        memcpy(&key, gfx_shader_key(fs), sizeof key);
        stamp |= key & 0x7fffffu;
        uint32_t *code = motion_material_code(spv, n, previous, target, stamp, &words);
        *m = (Material){fs, code ? gfx_shader_variant(fs, code, words, 1 + target * 33 + (unsigned)(previous + 1)) : NULL, previous, target, table[index]};
        free(code);
        table[index] = m;
    }
    plat_mutex_unlock(&lock);
    recent[slot] = m;
    return m ? m->variant : NULL;
}
