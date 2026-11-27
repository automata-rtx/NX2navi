#ifndef ROUTE_CADENCE_H
#define ROUTE_CADENCE_H

#include <stdint.h>

extern int route_cadence_on;
enum {
    CAD_LEASE_REQUEST, CAD_LEASE_CAPTURE_NS, CAD_PREFIX_SYNC_NS, CAD_BANK_WAIT_NS,
    CAD_PREFIX_FULL, CAD_PREFIX_CELLS, CAD_PREFIX_RESOLVE_NS, CAD_PREFIX_INSTALL_NS,
    CAD_COUNTERS
};
void route_cadence_add(unsigned kind, uint64_t value);
void route_cadence_delivery(uint64_t frame, uint64_t now, int shown, uint32_t width, uint32_t height);

#endif
