#ifndef FINITE_SHADOW_SCOPE_H
#define FINITE_SHADOW_SCOPE_H

typedef enum {
    FH_LATE_NO_POOL, FH_LATE_SCOPE_CHANGED, FH_LATE_PIPELINE_CHANGED, FH_LATE_INDIRECT,
    FH_LATE_ORIGINAL_FALLBACK, FH_LATE_ORIGINAL_NAMED, FH_LATE_ORIGINAL_COMPATIBILITY,
    FH_LATE_OUTCOMES,
} FhLateSelection;

static inline int finite_shadow_graphics_shape(int first, int fragment, int task, unsigned pooled)
{
    if (fragment != -1 && fragment != GFX_STAGE_FS) return 0;
    if (first == GFX_STAGE_VS && task != -1) return 0;
    if (first == GFX_STAGE_MS && task != -1 && task != GFX_STAGE_TS) return 0;
    if (first != GFX_STAGE_VS && first != GFX_STAGE_MS) return 0;
    return !(pooled & ~((1u << GFX_STAGE_VS) | (1u << GFX_STAGE_FS)));
}

static inline FhLateSelection finite_shadow_late_selection(int pool, int same_scope, int same_pipeline,
                                                           int attempted, int selected, int named)
{
    if (!pool) return FH_LATE_NO_POOL;
    if (!same_scope) return FH_LATE_SCOPE_CHANGED;
    if (selected) return FH_LATE_INDIRECT;
    if (!same_pipeline) return FH_LATE_PIPELINE_CHANGED;
    if (attempted) return FH_LATE_ORIGINAL_FALLBACK;
    return named ? FH_LATE_ORIGINAL_NAMED : FH_LATE_ORIGINAL_COMPATIBILITY;
}

#endif
