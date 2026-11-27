#ifndef ROUTE_CADENCE_H
#define ROUTE_CADENCE_H

#include <stdint.h>
#include "host.h"

extern int route_cadence_on, route_cadence_gpu, route_cadence_work_capture;
extern int route_player_cadence_on;
static inline int route_cadence_recording(void) { return route_cadence_on || route_player_cadence_on; }
enum { CAD_SKIP_RESIZE = 1, CAD_SKIP_LOADING, CAD_SKIP_PENDING_DRAWS, CAD_SKIP_NO_IMAGE, CAD_SKIP_NON_COLOR };
void route_cadence_skip(uint64_t frame, unsigned reason, uint32_t pending_draws);
void route_cadence_event(unsigned kind, uint64_t a, uint64_t b, uint64_t c);
enum { CAD_WAIT_FENCE = 1, CAD_WAIT_EXEC, CAD_WAIT_PREFIX, CAD_WAIT_RESULT, CAD_WAIT_PRESENT };
extern int route_cadence_wait_on;
void route_cadence_wait_record(unsigned role, uint64_t began, uint64_t fence,
                               uint64_t point, uint64_t handed, uint64_t done);
void route_cadence_present_fence(uint64_t app, uint64_t finished, uint64_t fence, uint64_t preassigned);
enum {
    CAD_LEASE_REQUEST, CAD_LEASE_CAPTURE_NS, CAD_PREFIX_SYNC_NS, CAD_BANK_WAIT_NS,
    CAD_PREFIX_FULL, CAD_PREFIX_CELLS, CAD_PREFIX_RESOLVE_NS, CAD_PREFIX_INSTALL_NS,
    CAD_NAMED_PLAN_NS, CAD_NAMED_INSTALL_NS, CAD_DRAW_PREP_NS, CAD_DECLARE_NS,
    CAD_NAMED_PLAN_CALLS, CAD_NAMED_INSTALL_CALLS, CAD_DRAW_PREP_CALLS, CAD_DECLARE_CALLS,
    CAD_TABLE_CELLS, CAD_MATERIAL_LOOKUPS, CAD_CONTINUATION_PLANS, CAD_CONTINUATION_KEPT, CAD_DESCRIPTOR_WRITES,
    CAD_DIRTY_CPU_MAP,
    CAD_DIRTY_GPU_MAP,
    CAD_DIRTY_PROTECTION,
    CAD_DIRTY_BYTES,
    CAD_DIRTY_ADDRESS,
    CAD_DIRTY_CONTENT,
    CAD_DIRTY_SCHEDULE,
    CAD_DIRTY_FALLBACK,
    CAD_DIRTY_SCENE,
    CAD_DIRTY_WATCH_ROWS,
    CAD_DIRTY_FRONTIER_ROWS,
    CAD_DIRTY_RETRY_ROWS,
    CAD_DIRTY_AUTHORED_ROWS,
    CAD_PREFIX_NO_BASE,
    CAD_PREFIX_MODE,
    CAD_PREFIX_EPOCH,
    CAD_PREFIX_KINDS,
    CAD_PREFIX_ORDER,
    CAD_PREFIX_VOLUME,
    CAD_PREFIX_WRITES,
    CAD_PREFIX_JOURNAL,
    CAD_PREFIX_PROOF_EPOCH,
    CAD_PREFIX_LIVE_JOURNAL,
    CAD_PREFIX_CENSUS,
    CAD_PREFIX_DISABLED,
    CAD_PHYSICAL_WRITES,
    CAD_CUT_ROTATIONS,
    CAD_CUT_WITHOUT_WRITES,
    CAD_GPU_SAMPLED_PARTS,
    CAD_GPU_MISSED_PARTS,
    CAD_GPU_SAMPLED_MIRROR_NS,
    CAD_MIRROR_TO_BYTES,
    CAD_MIRROR_FROM_BYTES,
    CAD_TEXTURE_UP_SOURCE_BYTES,
    CAD_TEXTURE_UPLOAD_CALLS,
    CAD_SCENE_MATCHES,
    CAD_CAPTURE_NO_PROJECTION, CAD_CAPTURE_POOL_CHANGED, CAD_CAPTURE_TEXTURE_EPOCH,
    CAD_CAPTURE_SCENE, CAD_CAPTURE_ORDINAL, CAD_CAPTURE_AUTHORED_JOURNAL, CAD_CAPTURE_EPOCH_RACE,
    CAD_CAPTURE_EMPTY,
    CAD_INDIRECT_SUBJECT,
    CAD_INDIRECT_ELIGIBLE,
    CAD_INDIRECT_READY,
    CAD_INDIRECT_ADMITTED,
    CAD_INDIRECT_FALLBACK,
    CAD_INDIRECT_PREFIX_OR_UNREADY,
    CAD_INDIRECT_DRIVER_WRITES,
    CAD_PROOF_RACE_MAPPING,
    CAD_PROOF_RACE_PROTECTION,
    CAD_PROOF_RACE_BYTES,
    CAD_PROOF_RACE_ORDERED,
    CAD_PROOF_RACE_CLOSED,
    CAD_PROOF_LEGACY_ONLY_ACCEPTED,
    CAD_CAPTURE_RANGE_UNAVAILABLE,
    CAD_CAPTURE_RANGE_RECHECK_FAILED,
    CAD_CAPTURE_RANGE_ACCEPTED,
    CAD_CAPTURE_RANGE_RECHECKED_ROWS,
    CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS
};
void route_cadence_add(unsigned kind, uint64_t value);
void route_cadence_delivery(uint64_t frame, uint64_t now, int shown, uint32_t width, uint32_t height, uint32_t source_format);

typedef struct CadenceScope {
    struct CadenceScope *parent;
    uint64_t started, children;
    unsigned kind;
} CadenceScope;
void route_cadence_scope_begin(CadenceScope *scope, unsigned kind);
void route_cadence_scope_end(CadenceScope *scope);
void route_cadence_scene(uint32_t width, uint32_t height);

#define CADENCE_SCOPE(name, kind) \
    CadenceScope name __attribute__((cleanup(route_cadence_scope_end))) = {0}; \
    if (route_cadence_on) route_cadence_scope_begin(&name, kind)

#endif
