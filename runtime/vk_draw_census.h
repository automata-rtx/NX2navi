// Opt-in frequency and static eligibility census for source shaders used by successful graphics draws.
#pragma once
#include "gfx.h"

// Replay thread only, after the pipeline is available and before any draw-record shader substitution. The caller
// gates this on NX2NAVI_DRAW_RECORD. Mesh draws are counted separately and never counted as prototype candidates.
void vk_draw_census_note(const GfxShader *vs, const GfxShader *fs, int mesh);
