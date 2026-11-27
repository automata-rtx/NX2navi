#ifndef ROUTE_CADENCE_H
#define ROUTE_CADENCE_H

#include <stdint.h>
#include "host.h"

extern int route_cadence_on;
enum {
    CAD_LEASE_REQUEST, CAD_LEASE_CAPTURE_NS, CAD_PREFIX_SYNC_NS, CAD_BANK_WAIT_NS,
    CAD_PREFIX_FULL, CAD_PREFIX_CELLS, CAD_PREFIX_RESOLVE_NS, CAD_PREFIX_INSTALL_NS,
    CAD_NAMED_PLAN_NS, CAD_NAMED_INSTALL_NS, CAD_DRAW_PREP_NS, CAD_DECLARE_NS,
    CAD_NAMED_PLAN_CALLS, CAD_NAMED_INSTALL_CALLS, CAD_DRAW_PREP_CALLS, CAD_DECLARE_CALLS,
    CAD_TABLE_CELLS, CAD_MATERIAL_LOOKUPS, CAD_CONTINUATION_PLANS, CAD_CONTINUATION_KEPT, CAD_DESCRIPTOR_WRITES,
    CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS
};
void route_cadence_add(unsigned kind, uint64_t value);
void route_cadence_delivery(uint64_t frame, uint64_t now, int shown, uint32_t width, uint32_t height);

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
