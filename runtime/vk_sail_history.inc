// Save the position after the sail shader has sampled wind and finished deforming each
// vertex. Adjacent draws with matching geometry can read the previous positions by vertex
// index. The guest fragment shader still decides which pieces of fabric survive its cutout.
int vk_sail_depth_shader(const GfxShader *vs) {
    static const uint8_t key[32] = {
        0x96,0x5f,0x48,0x99,0x89,0xd1,0x47,0x56,0x0b,0xf0,0x65,0x38,0xf5,0xeb,0x4a,0xce,
        0x68,0x60,0xa6,0x4f,0xd5,0xc9,0x69,0xa3,0x4b,0xf4,0x23,0xd8,0xe8,0x34,0x74,0x34};
    return vs && !memcmp(gfx_shader_key(vs), key, sizeof key);
}

static uint32_t *sail_history_code(const uint32_t *w, size_t n, size_t *words) {
    enum { Input = 1, StorageBuffer = 12, Block = 2, ArrayStride = 6, BuiltIn = 11,
           VertexIndex = 42, Binding = 33, DescriptorSet = 34, Offset = 35 };
    uint32_t entry = 0, per_vertex = 0, posptr = 0, pos = 0, flt = 0, vec = 0, vecptr = 0, sint = 0, uint = 0;
    size_t annotations = 0, globals = 0, exits = 0;
    uint32_t function = 0, import_id = 0;
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t *p = w + i;
        unsigned op = *p & 65535, len = *p >> 16;
        if (!len || len > n - i) return NULL;
        if (op == OpExtInstImport && len == 6 && !memcmp(p + 2, "GLSL.std.450", 13)) import_id = p[1];
        if (op == OpEntryPoint && p[1] == 0) entry = p[2];
        if (op == OpDecorate && !annotations) annotations = i;
        if (op == 72 && len == 5 && p[2] == 0 && p[3] == BuiltIn && p[4] == 0) per_vertex = p[1];
        if (op == 21 && len == 4 && p[2] == 32) { if (p[3]) sint = p[1]; else uint = p[1]; }
        if (op == OpTypeFloat && len == 3 && p[2] == 32) flt = p[1];
        if (op == OpTypeVector && p[2] == flt && p[3] == 4) vec = p[1];
        if (op == OpTypePointer && p[2] == Output) {
            if (p[3] == per_vertex) posptr = p[1];
            if (p[3] == vec) vecptr = p[1];
        }
        if (op == OpVariable && p[1] == posptr && p[3] == Output) pos = p[2];
        if (op == OpFunction) { if (!globals) globals = i; function = p[2]; }
        if (op == OpReturn && entry == function) ++exits;
    }
    if (!import_id || !entry || !pos || !vecptr || !uint || !sint || !annotations || !globals || exits != 1 || w[1] != 0x10300) return NULL;
    uint32_t *out = malloc((n + 512) * sizeof *out);
    if (!out) return NULL;
    uint32_t id = w[3], vertex = id++, varying = id++, previous = id++, current = id++;
    uint32_t pin = id++, arr = id++, block = id++, pblock = id++, pword = id++;
    uint32_t axis[4]; for (unsigned j = 0; j < 4; ++j) axis[j] = id++;
    size_t k = 5;
    memcpy(out, w, 5 * sizeof *out);
#define SAIL_OP(op, ...) do { const uint32_t a[] = {__VA_ARGS__}; \
    out[k++] = (1 + sizeof a / sizeof *a) << 16 | (op); memcpy(out + k, a, sizeof a); k += sizeof a / sizeof *a; } while (0)
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        unsigned op = w[i] & 65535, len = w[i] >> 16;
        if (i == annotations) {
            SAIL_OP(OpDecorate, vertex, BuiltIn, VertexIndex);
            SAIL_OP(OpDecorate, varying, Location, 1);
            SAIL_OP(OpDecorate, arr, ArrayStride, 4);
            SAIL_OP(OpDecorate, block, Block);
            SAIL_OP(72, block, 0, Offset, 0);
            SAIL_OP(OpDecorate, previous, DescriptorSet, 0); SAIL_OP(OpDecorate, previous, Binding, 7);
            SAIL_OP(OpDecorate, current, DescriptorSet, 0); SAIL_OP(OpDecorate, current, Binding, 8);
        }
        if (i == globals) {
            SAIL_OP(OpTypePointer, pin, Input, sint);
            SAIL_OP(29, arr, uint); SAIL_OP(30, block, arr);
            SAIL_OP(OpTypePointer, pblock, StorageBuffer, block); SAIL_OP(OpTypePointer, pword, StorageBuffer, uint);
            for (unsigned j = 0; j < 4; ++j) SAIL_OP(OpConstant, uint, axis[j], j);
            SAIL_OP(OpVariable, pin, vertex, Input); SAIL_OP(OpVariable, vecptr, varying, Output);
            SAIL_OP(OpVariable, pblock, previous, StorageBuffer); SAIL_OP(OpVariable, pblock, current, StorageBuffer);
        }
        if (op == OpFunction) function = w[i + 2];
        if (op == OpReturn && function == entry) {
            uint32_t v = id++, uv = id++, base = id++, dest = id++, clip = id++, size = id++, end = id++, saved[4];
            SAIL_OP(OpLoad, sint, v, vertex); SAIL_OP(124, uint, uv, v);
            SAIL_OP(196, uint, base, uv, axis[2]); // Four consecutive words per vertex.
            SAIL_OP(65, vecptr, dest, pos, axis[0]); SAIL_OP(OpLoad, vec, clip, dest);
            SAIL_OP(68, uint, size, previous, 0); SAIL_OP(130, uint, end, size, axis[1]);
            for (unsigned j = 0; j < 4; ++j) {
                uint32_t lane = id++, address = id++, value = id++, bits = id++, prior = id++, at = id++, read = id++;
                SAIL_OP(128, uint, lane, base, axis[j]); SAIL_OP(65, pword, address, current, axis[0], lane);
                SAIL_OP(OpCompositeExtract, flt, value, clip, j); SAIL_OP(124, uint, bits, value);
                // Indexed rendering may run a vertex more than once. All invocations store the same bits.
                SAIL_OP(229, uint, id++, address, axis[1], axis[0], bits);
                // An unmatched draw binds one zero word, so all four previous components become zero.
                SAIL_OP(OpExtInst, uint, prior, import_id, 38, lane, end);
                SAIL_OP(65, pword, at, previous, axis[0], prior); SAIL_OP(OpLoad, uint, read, at);
                saved[j] = id++; SAIL_OP(124, flt, saved[j], read);
            }
            uint32_t prev = id++; SAIL_OP(OpCompositeConstruct, vec, prev, saved[0], saved[1], saved[2], saved[3]);
            SAIL_OP(OpStore, varying, prev);
        }
        memcpy(out + k, w + i, len * sizeof *out);
        if (op == OpEntryPoint) out[k] += 2u << 16;
        k += len;
        if (op == OpEntryPoint) { out[k++] = vertex; out[k++] = varying; }
    }
#undef SAIL_OP
    out[3] = id; *words = k;
    return out;
}

const GfxShader *vk_sail_history_shader(const GfxShader *vs) {
    if (!vk_ctx()->has_vertex_stores || !vk_sail_depth_shader(vs)) return NULL;
    static PlatMutex lock = PLAT_MUTEX_INIT;
    static const GfxShader *result;
    if (__atomic_load_n(&result, __ATOMIC_ACQUIRE)) return result;
    plat_mutex_lock(&lock);
    if (!result) {
        uint64_t n;
        size_t words;
        const uint32_t *spv = gfx_shader_spirv(vs, &n);
        uint32_t *code = sail_history_code(spv, n, &words);
        const char *json = gfx_shader_res_json(vs);
        const char *list = strstr(json, "\"sbufs\"");
        const char *start = list ? strchr(list, '[') : NULL;
        const char *end = start ? strchr(start, ']') : NULL;
        static const char bindings[] = "{\"slot\":0,\"binding\":7,\"flags\":0},{\"slot\":1,\"binding\":8,\"flags\":1}";
        if (code && start && end && (size_t)(end-start-1) == strspn(start + 1, " \t\r\n")) {
            char *ref = malloc(strlen(json) + sizeof bindings);
            if (ref) {
                size_t prefix = (size_t)(start + 1 - json);
                memcpy(ref, json, prefix);
                memcpy(ref + prefix, bindings, sizeof bindings - 1);
                strcpy(ref + prefix + sizeof bindings - 1, end);
                const GfxShader *s = gfx_shader_variant_resources(vs, code, words, ref, 1);
                __atomic_store_n(&result, s, __ATOMIC_RELEASE);
                free(ref);
            }
        }
        free(code);
    }
    plat_mutex_unlock(&lock);
    return result;
}
