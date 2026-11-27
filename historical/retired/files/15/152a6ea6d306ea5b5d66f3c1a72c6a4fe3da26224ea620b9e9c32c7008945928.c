
#include "resource_core_effects.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int read_uniform(void *context, uint32_t set, uint32_t binding, uint64_t offset, size_t bytes, void *dst) {
    if (set || binding != 1 || bytes != 4 || (offset != 0 && offset != 4)) return 0;
    memcpy(dst, (const unsigned char *)context + offset, bytes);
    return 1;
}
int main(int argc, char **argv) {
    if (argc != 2) return 1;
    FILE *f = fopen(argv[1], "rb");
    if (!f || fseek(f, 0, SEEK_END)) return 2;
    long bytes = ftell(f);
    if (bytes <= 0 || bytes % 4 || fseek(f, 0, SEEK_SET)) return 3;
    uint32_t *spirv = malloc(bytes);
    if (!spirv || fread(spirv, 1, bytes, f) != (size_t)bytes) return 4;
    fclose(f);
    RcEffectProgram *program = rc_effect_compile(spirv, bytes / 4);
    if (!program || !rc_effect_supported(program)) return 5;
    const uint32_t address[] = {0x12345000u, 0x32u};
    RcEffectInputs inputs = {.read = read_uniform, .context = (void *)address, .direct_dispatch = 1,
                            .groups = {1,1,1}, .local = {1,1,1}};
    inputs.workspace_bytes = rc_effect_workspace_size(program);
    inputs.workspace = malloc(inputs.workspace_bytes);
    RcEffectRange ranges[8];
    size_t count = 0;
    RcEffectResult result = rc_effect_evaluate_definite_stores(program, &inputs, ranges, 8, &count);
    printf("rc_effect_evaluate %d: %zu ranges\n", result, count);
    if (result != RC_EFFECT_COMPLETE || count != 4 || !rc_effect_has_mirrored_gpa_store_plan(program)) return 6;
    for (unsigned i = 0; i < count; i++) {
        printf("%d set%u binding%u [%llx,+%llu)\n", ranges[i].kind, ranges[i].set, ranges[i].binding,
            (unsigned long long)ranges[i].begin, (unsigned long long)ranges[i].size);
        if (ranges[i].kind != (i & 1 ? RC_EFFECT_GPA_TWIN : RC_EFFECT_GPA) || ranges[i].set || ranges[i].binding != 2 || ranges[i].size != 4 ||
            ranges[i].begin != ((uint64_t)address[1] << 32) + address[0] + (i >= 2 ? 68 : 36)) return 7;
    }
    free(inputs.workspace);
    rc_effect_free(program);
    uint32_t *store[4] = {0};
    for (size_t i = 5, n = 0; i < (size_t)bytes / 4; i += spirv[i] >> 16)
        if ((spirv[i] & 0xffffu) == 62 && n < 4) store[n++] = spirv + i;
    if (!store[3]) return 8;
    // Same definite addresses, but the first twin writes a different value.
    uint32_t first_value = store[1][2];
    store[1][2] = store[3][2];
    program = rc_effect_compile(spirv, bytes / 4);
    if (!program || !rc_effect_has_definite_store_plan(program) || rc_effect_has_mirrored_gpa_store_plan(program)) return 9;
    rc_effect_free(program);
    store[1][2] = first_value;
    // No first primary store at all. Twin executes but cannot authorize its primary counterpart.
    uint32_t words = *store[0] >> 16;
    for (uint32_t i = 0; i < words; i++) store[0][i] = 1u << 16;
    program = rc_effect_compile(spirv, bytes / 4);
    if (!program || !rc_effect_has_definite_store_plan(program) || rc_effect_has_mirrored_gpa_store_plan(program)) return 10;
    rc_effect_free(program);
    free(spirv);
    return 0;
}
