#include "rc_native_rmw_word.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t *module_read(const char *path, size_t *count) {
    FILE *file = fopen(path, "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long bytes = ftell(file);
    assert(bytes > 0 && !(bytes % 4) && !fseek(file, 0, SEEK_SET));
    *count = (size_t)bytes / sizeof(uint32_t);
    uint32_t *words = malloc((size_t)bytes);
    assert(words && fread(words, sizeof *words, *count, file) == *count && !fclose(file));
    return words;
}

static uint32_t *match(uint32_t *words, size_t count, uint32_t op, unsigned slot, uint32_t value) {
    for (size_t i = 5; i < count; i += words[i] >> 16)
        if ((words[i] & 65535) == op && (words[i] >> 16) > slot && words[i + slot] == value)
            return words + i;
    return NULL;
}

static int names_selected(const RcNativeRmwWord *word) {
    return word->execution_model == 5365 && word->storage_set == 0 && word->storage_binding == 5 &&
        word->c0_set == 0 && word->c0_binding == 6 && word->c0_byte == 0x780;
}

static void exact_word(uint32_t *original, size_t count, const RcNativeRmwWord *plan) {
    assert(plan->atomic_word < count && plan->atomic_word == 52141 && (original[plan->atomic_word] & 65535) == 234);
    assert(names_selected(plan));
    const uint64_t guest = UINT64_C(0x2a349a000);
    for (uint32_t low = 0; low < 16; ++low) {
        uint64_t word;
        const uint64_t expected = guest + 32 + (low & ~3u);
        assert(rc_native_rmw_word_address(plan, UINT32_C(0xa349a000) + low, guest, 64, &word));
        assert(word == expected);
        assert(rc_native_rmw_word_address(plan, UINT32_C(0xfffffff0) + low, guest, 64, &word));
        assert(word == expected);
        assert(!rc_native_rmw_word_address(plan, low, guest, expected - guest + 3, &word));
        assert(!word);
    }
    uint64_t word;
    assert(!rc_native_rmw_word_address(plan, 0, guest + 2, 64, &word));
    assert(!rc_native_rmw_word_address(plan, 0, UINT64_MAX - 3, 8, &word));
}

static void extra_access(const uint32_t *original, size_t count, size_t atomic) {
    uint32_t *mutated = malloc((count + 4) * sizeof *mutated);
    assert(mutated);
    memcpy(mutated, original, atomic * sizeof *mutated);
    memcpy(mutated + atomic + 4, original + atomic, (count - atomic) * sizeof *mutated);
    mutated[atomic] = (4u << 16) | 61u;   // OpLoad
    mutated[atomic + 1] = original[atomic + 1];
    mutated[atomic + 2] = mutated[3]++;
    mutated[atomic + 3] = original[atomic + 3];
    RcNativeRmwWord rejected;
    assert(!rc_native_rmw_word(mutated, count + 4, &rejected));
    free(mutated);
}

int main(int argc, char **argv) {
    assert(argc == 4);
    size_t count;
    uint32_t *mesh = module_read(argv[1], &count);
    RcNativeRmwWord plan;
    assert(rc_native_rmw_word(mesh, count, &plan));
    exact_word(mesh, count, &plan);
    extra_access(mesh, count, plan.atomic_word);

    uint32_t *storage = match(mesh, count, 71, 1, 36);
    assert(storage && storage[2] == 34 && storage[3] == 0);
    storage[3] = 1;
    assert(rc_native_rmw_word(mesh, count, &plan) && !names_selected(&plan));
    storage[3] = 0;
    uint32_t *stride = match(mesh, count, 71, 1, 28);
    assert(stride && stride[2] == 6 && stride[3] == 4);
    stride[3] = 8;
    assert(!rc_native_rmw_word(mesh, count, &plan));
    stride[3] = 4;
    uint32_t *shift = match(mesh, count, 43, 2, 2590);
    assert(shift && shift[3] == 2);
    shift[3] = 3;
    assert(!rc_native_rmw_word(mesh, count, &plan));
    shift[3] = 2;
    assert(rc_native_rmw_word(mesh, count, &plan) && names_selected(&plan));
    assert(!rc_native_rmw_word(mesh, count - 1, &plan));
    free(mesh);

    for (int i = 2; i < argc; ++i) {
        uint32_t *module = module_read(argv[i], &count);
        assert(!rc_native_rmw_word(module, count, &plan));
        free(module);
    }
    puts("selected native mesh RMW word PASS (C0 byte 0x780; +32/+36/+40/+44; stride, shape, extra read, binding, sibling modules)");
    return 0;
}
