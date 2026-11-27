// Rewrite descriptor access after set 2 rebinding. A pipeline may use the result only when all of
// its pooled stages and the bound physical heap use the same indirection ABI.
enum {
    PI_SET_HEAP = 2, PI_SET_MAP = 3, PI_BIND_ROOT = 0, PI_BIND_PAGES = 1, PI_BIND_MARKS = 2,
    PI_2D = 2, PI_ARRAY = 3, PI_SAMPLER = 16,
    PI_IMAGE_COUNT = 32768, PI_SAMPLER_COUNT = 4096, PI_PAGE_SHIFT = 6,
    PI_PAGE_MASK = (1 << PI_PAGE_SHIFT) - 1, PI_IMAGE_PAGES = PI_IMAGE_COUNT >> PI_PAGE_SHIFT,
};
enum {
    PI_EXT_INST = 12, PI_ENTRY_POINT = 15, PI_EXEC_MODE = 16, PI_EXEC_MODE_ID = 331,
    PI_TYPE_INT = 21, PI_TYPE_BOOL = 20, PI_TYPE_IMAGE = 25, PI_TYPE_SAMPLER = 26,
    PI_TYPE_ARRAY = 28, PI_TYPE_RUNTIME_ARRAY = 29,
    PI_TYPE_STRUCT = 30, PI_TYPE_POINTER = 32, PI_CONSTANT = 43, PI_FUNCTION = 54, PI_VARIABLE = 59,
    PI_LOAD = 61, PI_STORE = 62, PI_ACCESS = 65, PI_IN_BOUNDS = 66, PI_DECORATE = 71, PI_MEMBER_DECORATE = 72,
    PI_BITCAST = 124, PI_IADD = 128, PI_SELECT = 169, PI_ULESS = 176, PI_RIGHT_SHIFT = 194, PI_AND = 199,
    PI_BLOCK = 2, PI_ARRAY_STRIDE = 6, PI_BUILTIN = 11, PI_NON_WRITABLE = 24, PI_BINDING = 33, PI_DESCRIPTOR_SET = 34,
    PI_OFFSET = 35, PI_NON_UNIFORM = 5300, PI_STORAGE_BUFFER = 12,
};

typedef struct {
    uint32_t *words;
    uint64_t count;
    uint32_t kinds;
} SpirvPoolIndirect;

typedef struct {
    uint32_t binding, set, type, constant;
    uint8_t descriptor, array, pointer;
    unsigned non_uniform : 1;
    unsigned heap : 1;
} SpirvPoolIndirectId;

static void pool_indirect_emit(uint32_t **out, uint32_t op, uint32_t count, const uint32_t *operands) {
    *(*out)++ = (count + 1) << 16 | op;
    memcpy(*out, operands, count * sizeof *operands);
    *out += count;
}

static SpirvPoolIndirect spirv_pool_indirect(const uint32_t *words, uint64_t n, int marks, int early_ok) {
    SpirvPoolIndirect result = {0};
    if (n < 5 || words[0] != 0x07230203u || words[1] < 0x00010300u || words[1] > 0x00010600u ||
        !words[3] || words[3] > (1u << 22)) return result;
    const uint32_t bound = words[3];
    const int full_interface = words[1] >= 0x00010400u;
    SpirvPoolIndirectId *ids = calloc(bound, sizeof *ids);
    if (!ids) return result;
    uint64_t declarations = 0, functions = 0, sites = 0, entries = 0, mode_end = 0;
    uint32_t uint_t = 0, sint_t = 0, bool_t = 0, ptr_uint = 0, kinds = 0;
    uint32_t fragment = 0;
    int early = marks && early_ok;
    for (uint64_t i = 5; i < n;) {
        const uint32_t *w = words + i;
        const uint32_t op = w[0] & 0xffff, len = w[0] >> 16;
        if (!len || len > n - i) goto done;
        if (op == PI_FUNCTION) { functions = i; break; }
        if (op == PI_ENTRY_POINT || op == PI_EXEC_MODE || op == PI_EXEC_MODE_ID) mode_end = i + len;
        if (op == PI_ENTRY_POINT && len >= 3) {
            entries++;
            if (w[1] == 4) fragment = w[2];
        }
        if ((op == PI_EXEC_MODE && len >= 3 && w[2] == 9) ||
            (op == PI_VARIABLE && len >= 4 && w[3] == PI_STORAGE_BUFFER)) early = 0;
        if (!declarations && op >= 19 && op <= 39) declarations = i;
        if (op == PI_DECORATE && len >= 3 && w[1] < bound) {
            if (len == 4 && w[2] == PI_BINDING && w[3] < UINT32_MAX) ids[w[1]].binding = w[3] + 1;
            if (len == 4 && w[2] == PI_DESCRIPTOR_SET && w[3] < UINT32_MAX) ids[w[1]].set = w[3] + 1;
            if (len == 3 && w[2] == PI_NON_UNIFORM) ids[w[1]].non_uniform = 1;
            if (len == 4 && w[2] == PI_BUILTIN && (w[3] == 20 || w[3] == 22 || w[3] == 5014)) early = 0;
        } else if (op == PI_TYPE_INT && len == 4 && w[1] < bound && w[2] == 32) {
            if (w[3]) sint_t = w[1];
            else uint_t = w[1];
        } else if (op == PI_TYPE_BOOL && len == 2 && w[1] < bound) {
            bool_t = w[1];
        } else if (op == PI_TYPE_POINTER && len == 4 && w[1] < bound && uint_t &&
                   w[2] == PI_STORAGE_BUFFER && w[3] == uint_t) {
            ptr_uint = w[1];
        } else if (op == PI_TYPE_IMAGE && len >= 9 && w[1] < bound && w[3] == 1 &&
                   w[4] != 1 && w[5] <= 1 && !w[6] && w[7] == 1) {
            ids[w[1]].descriptor = (uint8_t)(PI_2D + w[5] + 1);
        } else if (op == PI_TYPE_SAMPLER && len == 2 && w[1] < bound) {
            ids[w[1]].descriptor = PI_SAMPLER + 1;
        } else if (op == PI_CONSTANT && len == 4 && w[2] < bound &&
                   ((uint_t && w[1] == uint_t) || (sint_t && w[1] == sint_t))) {
            ids[w[2]].constant = w[3];
        } else if (op == PI_TYPE_ARRAY && len == 4 && w[1] < bound && w[2] < bound && w[3] < bound) {
            uint8_t family = ids[w[2]].descriptor;
            if (ids[w[3]].constant == (family == PI_SAMPLER + 1 ? PI_SAMPLER_COUNT : PI_IMAGE_COUNT))
                ids[w[1]].array = family;
        } else if (op == PI_TYPE_POINTER && len == 4 && w[1] < bound && w[3] < bound && !w[2]) {
            ids[w[1]].pointer = ids[w[3]].array;
        } else if (op == PI_VARIABLE && len == 4 && w[1] < bound && w[2] < bound && !w[3]) {
            ids[w[2]].descriptor = ids[w[1]].pointer;
        }
        i += len;
    }
    if (!declarations || !functions || !entries || !uint_t) goto done;
    for (uint32_t id = 1; id < bound; ++id) {
        if (ids[id].set == PI_SET_MAP + 1) goto done;
        if (ids[id].set != PI_SET_HEAP + 1) continue;
        uint32_t binding = ids[id].binding - 1;
        if ((binding != PI_2D && binding != PI_ARRAY && binding != PI_SAMPLER) ||
            ids[id].descriptor != binding + 1) goto done;
        ids[id].heap = 1;
    }
    for (uint64_t i = declarations; i < n;) {
        const uint32_t *w = words + i;
        const uint32_t op = w[0] & 0xffff, len = w[0] >> 16;
        if (!len || len > n - i) goto done;
        if (op >= 41 && len >= 3 && (w[1] == uint_t || (sint_t && w[1] == sint_t)) && w[2] < bound)
            ids[w[2]].type = w[1];
        if (i >= functions) {
            if (op == 99 || (op >= 227 && op <= 242) || op == 252 || op == 4416 || op == 5380) early = 0;
            // Reject unknown uses of a heap variable. The ordinary direct access is the only pointer
            // construction covered by this rewrite. Treat ambiguous operands conservatively.
            if (op != 8 && op != 317) for (uint32_t j = 1; j < len; ++j) {
                if (op == PI_EXT_INST && j == 4) continue;   // instruction number in the imported set
                if (w[j] >= bound || !ids[w[j]].heap) continue;
                if ((op != PI_ACCESS && op != PI_IN_BOUNDS) || len != 5 || j != 3 || w[2] >= bound ||
                    w[4] >= bound || !ids[w[4]].type) goto done;
                uint32_t binding = ids[w[j]].binding - 1;
                kinds |= UINT32_C(1) << binding;
                sites++;
            }
        }
        i += len;
    }
    if (!sites || sites > ((UINT32_MAX - bound) / 14u) ||
        n > SIZE_MAX / sizeof(uint32_t) - (256u + 3u * entries + 90u * sites)) goto done;
    uint32_t *buffer = malloc((size_t)(n + 256u + 3u * entries + 90u * sites) * sizeof *buffer);
    if (!buffer) goto done;
    uint32_t *out = buffer + 5;
    memcpy(buffer, words, 5 * sizeof *buffer);
    uint32_t next = bound;
    const int new_bool = !bool_t, new_ptr_uint = !ptr_uint;
    if (new_bool) bool_t = next++;
    if (new_ptr_uint) ptr_uint = next++;
    uint32_t runtime_array = next++, block = next++, ptr_block = next++;
    uint32_t root = next++, pages = next++, mark = marks ? next++ : 0;
    uint32_t zero = next++, one = next++, shift = next++, mask = next++;
    uint32_t array_base = next++, sampler_base = next++, images_limit = next++, samplers_limit = next++;
    uint32_t first_site_id = next;
    uint32_t *keep = out;
    early = early && fragment && entries == 1 && mode_end && mode_end < declarations &&
        (kinds & ((1u << PI_2D) | (1u << PI_ARRAY)));
#define PI_EMIT(op, ...) do { \
    const uint32_t operands[] = {__VA_ARGS__}; \
    pool_indirect_emit(&out, op, sizeof operands / sizeof *operands, operands); \
} while (0)
    for (uint64_t i = 5; i < declarations;) {
        const uint32_t op = words[i] & 0xffff, len = words[i] >> 16;
        if (early && i == mode_end) PI_EMIT(PI_EXEC_MODE, fragment, 9);
        memcpy(out, words + i, len * sizeof *out);
        keep = out;
        out += len;
        if (op == PI_ENTRY_POINT && full_interface) {
            keep[0] = (len + 2 + (mark != 0)) << 16 | op;
            *out++ = root;
            *out++ = pages;
            if (mark) *out++ = mark;
        }
        i += len;
    }
    PI_EMIT(PI_DECORATE, runtime_array, PI_ARRAY_STRIDE, 4);
    PI_EMIT(PI_DECORATE, block, PI_BLOCK);
    PI_EMIT(PI_MEMBER_DECORATE, block, 0, PI_OFFSET, 0);
    PI_EMIT(PI_DECORATE, root, PI_DESCRIPTOR_SET, PI_SET_MAP);
    PI_EMIT(PI_DECORATE, root, PI_BINDING, PI_BIND_ROOT);
    PI_EMIT(PI_DECORATE, root, PI_NON_WRITABLE);
    PI_EMIT(PI_DECORATE, pages, PI_DESCRIPTOR_SET, PI_SET_MAP);
    PI_EMIT(PI_DECORATE, pages, PI_BINDING, PI_BIND_PAGES);
    PI_EMIT(PI_DECORATE, pages, PI_NON_WRITABLE);
    if (mark) {
        PI_EMIT(PI_DECORATE, mark, PI_DESCRIPTOR_SET, PI_SET_MAP);
        PI_EMIT(PI_DECORATE, mark, PI_BINDING, PI_BIND_MARKS);
    }
    for (uint64_t i = functions; i < n;) {
        const uint32_t *w = words + i;
        const uint32_t op = w[0] & 0xffff, len = w[0] >> 16;
        if ((op == PI_ACCESS || op == PI_IN_BOUNDS) && len == 5 && w[3] < bound && ids[w[3]].heap) {
            // Each site reserves a fixed block so the new physical index can be decorated before its definition.
            if (ids[w[2]].non_uniform || ids[w[4]].non_uniform)
                PI_EMIT(PI_DECORATE, next + 10, PI_NON_UNIFORM);
            next += 14;
        }
        i += len;
    }
    memcpy(out, words + declarations, (size_t)(functions - declarations) * sizeof *out);
    out += functions - declarations;
    if (new_bool) PI_EMIT(PI_TYPE_BOOL, bool_t);
    if (new_ptr_uint) PI_EMIT(PI_TYPE_POINTER, ptr_uint, PI_STORAGE_BUFFER, uint_t);
    PI_EMIT(PI_CONSTANT, uint_t, zero, 0);
    PI_EMIT(PI_CONSTANT, uint_t, one, 1);
    PI_EMIT(PI_CONSTANT, uint_t, shift, PI_PAGE_SHIFT);
    PI_EMIT(PI_CONSTANT, uint_t, mask, PI_PAGE_MASK);
    PI_EMIT(PI_CONSTANT, uint_t, array_base, PI_IMAGE_PAGES);
    PI_EMIT(PI_CONSTANT, uint_t, sampler_base, PI_IMAGE_PAGES * 2);
    PI_EMIT(PI_CONSTANT, uint_t, images_limit, PI_IMAGE_COUNT);
    PI_EMIT(PI_CONSTANT, uint_t, samplers_limit, PI_SAMPLER_COUNT);
    PI_EMIT(PI_TYPE_RUNTIME_ARRAY, runtime_array, uint_t);
    PI_EMIT(PI_TYPE_STRUCT, block, runtime_array);
    PI_EMIT(PI_TYPE_POINTER, ptr_block, PI_STORAGE_BUFFER, block);
    PI_EMIT(PI_VARIABLE, ptr_block, root, PI_STORAGE_BUFFER);
    PI_EMIT(PI_VARIABLE, ptr_block, pages, PI_STORAGE_BUFFER);
    if (mark) PI_EMIT(PI_VARIABLE, ptr_block, mark, PI_STORAGE_BUFFER);
    uint32_t site = first_site_id;
    for (uint64_t i = functions; i < n;) {
        const uint32_t *w = words + i;
        const uint32_t op = w[0] & 0xffff, len = w[0] >> 16;
        if ((op == PI_ACCESS || op == PI_IN_BOUNDS) && len == 5 && w[3] < bound && ids[w[3]].heap) {
            uint32_t index = w[4], binding = ids[w[3]].binding - 1;
            const int sampler = binding == PI_SAMPLER;
            if (ids[index].type != uint_t) {
                PI_EMIT(PI_BITCAST, uint_t, site, index);
                index = site;
            }
            PI_EMIT(PI_ULESS, bool_t, site + 1, index, sampler ? samplers_limit : images_limit);
            PI_EMIT(PI_SELECT, uint_t, site + 2, site + 1, index, zero);
            PI_EMIT(PI_RIGHT_SHIFT, uint_t, site + 3, site + 2, shift);
            PI_EMIT(PI_IADD, uint_t, site + 4, site + 3, sampler ? sampler_base : binding == PI_ARRAY ? array_base : zero);
            PI_EMIT(PI_ACCESS, ptr_uint, site + 5, root, zero, site + 4);
            PI_EMIT(PI_LOAD, uint_t, site + 6, site + 5);
            PI_EMIT(PI_AND, uint_t, site + 7, site + 2, mask);
            PI_EMIT(PI_IADD, uint_t, site + 8, site + 6, site + 7);
            PI_EMIT(PI_ACCESS, ptr_uint, site + 9, pages, zero, site + 8);
            PI_EMIT(PI_LOAD, uint_t, site + 11, site + 9);
            PI_EMIT(PI_SELECT, uint_t, site + 10, site + 1, site + 11, zero);
            PI_EMIT(op, w[1], w[2], w[3], site + 10);
            if (mark && !sampler) {
                PI_EMIT(PI_IADD, uint_t, site + 12, site + 2, binding == PI_ARRAY ? images_limit : zero);
                PI_EMIT(PI_ACCESS, ptr_uint, site + 13, mark, zero, site + 12);
                PI_EMIT(PI_STORE, site + 13, one);
            }
            site += 14;
        } else {
            memcpy(out, w, len * sizeof *out);
            out += len;
        }
        i += len;
    }
#undef PI_EMIT
    buffer[3] = next;
    result = (SpirvPoolIndirect){buffer, (uint64_t)(out - buffer), kinds};
done:
    free(ids);
    return result;
}
