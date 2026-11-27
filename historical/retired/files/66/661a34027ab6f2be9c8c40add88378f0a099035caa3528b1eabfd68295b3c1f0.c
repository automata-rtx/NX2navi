#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The same rebind pass used by the runtime supplies the descriptor family tags.
#define VK_POOL_TEX 32768
#define VK_POOL_SAMP 4096
#define VK_POOL_KINDS 16
enum {
    SPV_OP_CONSTANT = 43, SPV_OP_FUNCTION = 54, SPV_OP_TYPE_POINTER = 32,
    SPV_OP_VARIABLE = 59, SPV_OP_DECORATE = 71, SPV_DEC_BINDING = 33, SPV_DEC_DESCRIPTOR_SET = 34,
};
static uint32_t vk_pool_kinds_used;
#include "rebind-under-test.inc"
#include "lane/runtime/spirv_pool_indirect.inc"

int main(int argc, char **argv) {
    if (argc != 5) return 1;
    FILE *file = fopen(argv[1], "rb");
    if (!file || fseek(file, 0, SEEK_END)) return 1;
    long bytes = ftell(file);
    if (bytes < 20 || (bytes % 4) || fseek(file, 0, SEEK_SET)) return 1;
    uint32_t *direct = malloc((size_t)bytes);
    if (!direct || fread(direct, (size_t)bytes, 1, file) != 1 || fclose(file)) return 1;
    const uint64_t words = (uint64_t)bytes / 4;
    uint32_t *rebound = atoi(argv[4]) ? spirv_pool_rebind(direct, words) : NULL;
    SpirvPoolIndirect result = spirv_pool_indirect(rebound ? rebound : direct, words, atoi(argv[3]), 1);
    free(rebound);
    free(direct);
    if (!result.words) {
        printf("%#x\n", vk_pool_kinds_used);
        return vk_pool_kinds_used ? 2 : 3;
    }
    file = fopen(argv[2], "wb");
    if (!file || fwrite(result.words, sizeof *result.words, (size_t)result.count, file) != result.count ||
        fclose(file)) return 1;
    printf("%#x\n", result.kinds);
    free(result.words);
    return 0;
}
