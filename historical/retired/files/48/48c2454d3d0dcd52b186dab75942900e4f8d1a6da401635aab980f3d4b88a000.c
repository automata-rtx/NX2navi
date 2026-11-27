#include "resource_core_effects.h"
#include "gpa_writer_spv.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    RcEffectProgram *program = rc_effect_compile(focused_gpa_writer_spv, sizeof focused_gpa_writer_spv / sizeof(uint32_t));
    assert(program && rc_effect_supported(program));
    const size_t size = rc_effect_workspace_size(program);
    void *scratch = calloc(1, size);
    assert(scratch);
    RcEffectInputs input = {.direct_dispatch = 1, .groups = {1, 1, 1}, .local = {1, 1, 1},
                           .workspace = scratch, .workspace_bytes = size};
    RcEffectRange range[8];
    size_t count = 0;
    assert(rc_effect_evaluate(program, &input, range, 8, &count) == RC_EFFECT_COMPLETE);
    assert(count && count <= 2);
    for (size_t i = 0; i < count; ++i)
        assert(range[i].kind == RC_EFFECT_GPA && range[i].set == 0 && range[i].binding == 1 &&
               range[i].begin == UINT64_C(0x8000010020) && range[i].size == 4);
    printf("Production reflection's existing GPA footprint recognizer proved %zu exact [0x8000010020,+4) range(s).\n", count);
    free(scratch);
    rc_effect_free(program);
    return 0;
}
