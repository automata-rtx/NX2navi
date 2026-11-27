#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mesh_fb.h"
#include "resource_core_inventory.h"
#include "meshfb_task_pointer_probe_task_spv.h"
#include "meshfb_task_pointer_probe_mesh_spv.h"

static MeshFbInfo fake_info(uint32_t stage, int fed_by_task) {
    uint8_t control[0x880] = {0}, code[0x100] = {0};
    const uint32_t magic = 0x98761234u, len = sizeof code, header = stage << 16;
    const uint32_t w58 = 32u | 1u << 24, w5c = 3u << 24 | (fed_by_task ? 1u << 16 : 0), w60 = 64u | 32u << 16;
    memcpy(control, &magic, 4);
    memcpy(control + 0x38, &len, 4);
    memcpy(control + 0x54, &header, 4);
    memcpy(control + 0x58, &w58, 4);
    if (stage == 7) {
        memcpy(control + 0x5c, &w5c, 4);
        memcpy(control + 0x60, &w60, 4);
        code[0x35] = 0xf0;
        code[0x36] = 0x0f;
    }
    MeshFbInfo result;
    char error[256];
    assert(meshfb_info(control, code, (int)stage, &result, error, sizeof error));
    return result;
}

static int coverage(void *data, const RcWriteBinding *writer) {
    unsigned *writes = data;
    assert(!writer->set && writer->binding < 6 && writer->count == 1);
    *writes |= 1u << writer->binding;
    return 1;
}

static void output(const char *path, const uint32_t *words, uint64_t count) {
    assert(words && count && path);
    unsigned shader = 0;
    for (uint64_t at = 5; at < count; at += words[at] >> 16) {
        assert(words[at] >> 16);
        if ((words[at] & 0xffffu) != 17) continue;
        assert(words[at + 1] != 5283);
        shader += words[at + 1] == 1;
    }
    assert(shader == 1);
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(words, 4, (size_t)count, f) == count && !fclose(f));
}

static uint32_t *with_explicit_shader(const uint32_t *old, size_t count) {
    uint32_t *result = malloc((count + 2) * sizeof *result);
    assert(result);
    memcpy(result, old, 5 * sizeof *result);
    result[5] = 2u << 16 | 17u;
    result[6] = 1;
    memcpy(result + 7, old + 5, (count - 5) * sizeof *result);
    return result;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    const MeshFbInfo task = fake_info(6, 0), mesh = fake_info(7, 1);
    uint64_t words;
    char error[256];
    unsigned authored = 0, converted = 0;
    assert(rc_write_inventory_covered(meshfb_task_pointer_probe_task_spv, sizeof meshfb_task_pointer_probe_task_spv / 4,
                                      coverage, &authored));
    assert(authored == (1u << 2));
    uint32_t *code = meshfb_task_cs(meshfb_task_pointer_probe_task_spv, sizeof meshfb_task_pointer_probe_task_spv / 4,
                                    &task, 3, &words, error, sizeof error);
    assert(code && rc_write_inventory_covered(code, (size_t)words, coverage, &converted));
    assert(converted == ((1u << 2) | (1u << 3)));
    output(argv[1], code, words);
    uint32_t *implicit_code = code;
    const uint64_t implicit_words = words;
    const size_t task_words = sizeof meshfb_task_pointer_probe_task_spv / 4;
    uint32_t *explicit_shader = with_explicit_shader(meshfb_task_pointer_probe_task_spv, task_words);
    code = meshfb_task_cs(explicit_shader, task_words + 2, &task, 3, &words, error, sizeof error);
    assert(code && words == implicit_words && !memcmp(code, implicit_code, (size_t)words * 4));
    output(argv[1], code, words);
    free(explicit_shader);
    free(implicit_code);
    free(code);
    authored = converted = 0;
    assert(rc_write_inventory_covered(meshfb_task_pointer_probe_mesh_spv, sizeof meshfb_task_pointer_probe_mesh_spv / 4,
                                      coverage, &authored));
    assert(!authored);
    code = meshfb_mesh_cs(meshfb_task_pointer_probe_mesh_spv, sizeof meshfb_task_pointer_probe_mesh_spv / 4,
                          &mesh, 3, task.payload_bytes / 4, &words, error, sizeof error);
    assert(code && rc_write_inventory_covered(code, (size_t)words, coverage, &converted));
    assert(converted == (1u << 4));
    output(argv[2], code, words);
    free(code);
    puts("actual fallback shader conversion: TASK only writes its declared guest table and private workspace; mesh writes private workspace only");
    return 0;
}
