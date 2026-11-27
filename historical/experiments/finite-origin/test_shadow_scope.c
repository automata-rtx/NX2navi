#include <assert.h>
#include <stdio.h>

enum { GFX_STAGE_VS, GFX_STAGE_TCS, GFX_STAGE_TES, GFX_STAGE_GS, GFX_STAGE_FS, GFX_STAGE_CS,
       GFX_STAGE_TS, GFX_STAGE_MS };
#include "source/runtime/finite_shadow_scope.h"

int main(void)
{
    const unsigned fragment_pool = 1u << GFX_STAGE_FS;
    // The original VS/FS input is eligible before the existing indirect
    // variant replaces the pipeline. The transition can still issue a draw.
    assert(finite_shadow_graphics_shape(GFX_STAGE_VS, GFX_STAGE_FS, -1, fragment_pool));
    assert(finite_shadow_late_selection(1, 1, 0, 1, 1, 1) == FH_LATE_INDIRECT);
    assert(finite_shadow_late_selection(1, 1, 1, 1, 0, 1) == FH_LATE_ORIGINAL_FALLBACK);
    // A native task and mesh pair with no pooled geometry keeps its eligible
    // fragment inputs. A pool access in either geometry stage still refuses.
    assert(finite_shadow_graphics_shape(GFX_STAGE_MS, GFX_STAGE_FS, GFX_STAGE_TS, fragment_pool));
    assert(finite_shadow_graphics_shape(GFX_STAGE_MS, GFX_STAGE_FS, -1, fragment_pool));
    assert(!finite_shadow_graphics_shape(GFX_STAGE_MS, GFX_STAGE_FS, GFX_STAGE_TS,
                                       fragment_pool | (1u << GFX_STAGE_MS)));
    assert(!finite_shadow_graphics_shape(GFX_STAGE_MS, GFX_STAGE_FS, GFX_STAGE_TS,
                                       fragment_pool | (1u << GFX_STAGE_TS)));
    assert(finite_shadow_late_selection(1, 1, 1, 0, 0, 1) == FH_LATE_ORIGINAL_NAMED);
    // Failure and unexpected scope transitions remain separate from any
    // source evidence acquired before planning.
    assert(finite_shadow_late_selection(1, 0, 0, 1, 1, 1) == FH_LATE_SCOPE_CHANGED);
    assert(finite_shadow_late_selection(0, 1, 0, 1, 1, 0) == FH_LATE_NO_POOL);
    assert(finite_shadow_late_selection(1, 1, 0, 0, 0, 1) == FH_LATE_PIPELINE_CHANGED);
    assert(finite_shadow_late_selection(1, 1, 1, 0, 0, 0) == FH_LATE_ORIGINAL_COMPATIBILITY);
    puts("original packed geometry and late pool selection cases passed");
    return 0;
}
