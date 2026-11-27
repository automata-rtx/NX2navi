// Local diagnostic build only. No release target defines AREA_HISTORY_DIAGNOSTIC.
#pragma once
#ifdef AREA_HISTORY_DIAGNOSTIC
#include "cpu.h"
void area_diag_camera(const float pos[3], const float forward[3]);
void area_diag_day(Cpu *c);
void area_diag_pad(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry);
void area_diag_texture_counts(uint64_t out[12]);
void area_diag_flight_trigger(void);
#endif
