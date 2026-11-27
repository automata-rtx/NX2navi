// Offline analysis of explicitly retained final module bytes.
#include <stdint.h>
#define VK_POOL_KINDS 16
enum { OBS_SAMPLER_BLOCKS = 512, OBS_SAMPLER_VALUES = 64, OBS_SAMPLER_DECORATIONS = 16 };
typedef struct { uint32_t id, first, last; int reached; } SamplerObservedBlock;

static int sampler_observed_value(const uint32_t *values, unsigned count, uint32_t id) {
    for (unsigned i = 0; i < count; ++i) if (values[i] == id) return 1;
    return 0;
}

// Require a direct, same-block AccessChain -> Load -> SampledImage -> sample/gather chain in the final module.
// The selected pipeline and its libraries supply the real stage. This checks static control flow.
static int sampler_observed_block_uses(const uint32_t *words, uint32_t first, uint32_t last, uint32_t sampler) {
    uint32_t access[OBS_SAMPLER_VALUES], load[OBS_SAMPLER_VALUES], combined[OBS_SAMPLER_VALUES];
    unsigned n_access = 0, n_load = 0, n_combined = 0;
    for (uint32_t i = first; i < last; i += words[i] >> 16) {
        const uint32_t op = words[i] & 0xffff, len = words[i] >> 16;
        if ((op == 65 || op == 66) && len >= 5 && words[i + 3] == sampler && n_access < OBS_SAMPLER_VALUES)
            access[n_access++] = words[i + 2];
        if (op == 61 && len >= 4 && sampler_observed_value(access, n_access, words[i + 3]) &&
            n_load < OBS_SAMPLER_VALUES) load[n_load++] = words[i + 2];
        if (op == 86 && len >= 5 && sampler_observed_value(load, n_load, words[i + 4]) &&
            n_combined < OBS_SAMPLER_VALUES) combined[n_combined++] = words[i + 2];
        if (((op >= 87 && op <= 94) || op == 96 || op == 97) && len >= 5 &&
            sampler_observed_value(combined, n_combined, words[i + 3])) return 1;
    }
    return 0;
}

static void sampler_observed_block_push(SamplerObservedBlock *blocks, unsigned count, uint16_t *work,
                                        unsigned *pending, uint32_t label) {
    for (unsigned i = 0; i < count; ++i) if (blocks[i].id == label) {
        if (!blocks[i].reached) {
            blocks[i].reached = 1;
            work[(*pending)++] = (uint16_t)i;
        }
        break;
    }
}

__declspec(dllexport) int sampler_observed_module_uses(const uint32_t *words, uint64_t size) {
    if (size < 5 || size > UINT32_MAX) return 0;
    uint32_t entry = 0, sampler = 0, body = 0;
    uint32_t set_two[OBS_SAMPLER_DECORATIONS], binding_sampler[OBS_SAMPLER_DECORATIONS];
    unsigned sets = 0, bindings = 0;
    for (uint32_t i = 5; i < size;) {
        const uint32_t op = words[i] & 0xffff, len = words[i] >> 16;
        if (!len || len > size - i) return 0;
        if (op == 15 && len >= 5 && words[i + 3] == UINT32_C(0x6e69616d) && !(words[i + 4] & 255)) {
            if (entry) return 0;
            entry = words[i + 2];
        }
        if (op == 71 && len >= 4) {
            if (words[i + 2] == 34 && words[i + 3] == 2 && sets < OBS_SAMPLER_DECORATIONS)
                set_two[sets++] = words[i + 1];
            if (words[i + 2] == 33 && words[i + 3] == VK_POOL_KINDS && bindings < OBS_SAMPLER_DECORATIONS)
                binding_sampler[bindings++] = words[i + 1];
        }
        if (op == 54 && len >= 5 && words[i + 2] == entry) {
            body = i + len;
            break;
        }
        i += len;
    }
    if (!body) return 0;
    for (unsigned i = 0; i < bindings; ++i) {
        if (!sampler_observed_value(set_two, sets, binding_sampler[i])) continue;
        if (sampler) return 0;
        sampler = binding_sampler[i];
    }
    if (!sampler) return 0;

    SamplerObservedBlock blocks[OBS_SAMPLER_BLOCKS];
    uint16_t work[OBS_SAMPLER_BLOCKS];
    unsigned count = 0;
    for (uint32_t i = body; i < size;) {
        const uint32_t op = words[i] & 0xffff, len = words[i] >> 16;
        if (!len || len > size - i) return 0;
        if (op == 248 || op == 56) {
            if (count) blocks[count - 1].last = i;
            if (op == 56) break;
            if (len != 2 || count == OBS_SAMPLER_BLOCKS) return 0;
            blocks[count++] = (SamplerObservedBlock){.id = words[i + 1], .first = i + len};
        }
        i += len;
    }
    if (!count || !blocks[count - 1].last) return 0;
    unsigned pending = 0;
    sampler_observed_block_push(blocks, count, work, &pending, blocks[0].id);
    while (pending) {
        const SamplerObservedBlock *block = &blocks[work[--pending]];
        if (sampler_observed_block_uses(words, block->first, block->last, sampler)) return 1;
        uint32_t i = block->first;
        while (i < block->last) {
            const uint32_t op = words[i] & 0xffff, len = words[i] >> 16;
            if ((op == 249 || op == 250 || op == 251) && len >= (op == 249 ? 2u : 3u)) {
                sampler_observed_block_push(blocks, count, work, &pending, words[i + (op == 249 ? 1 : 2)]);
                if (op == 250 && len >= 4)
                    sampler_observed_block_push(blocks, count, work, &pending, words[i + 3]);
            }
            i += len;
        }
    }
    return 0;
}

