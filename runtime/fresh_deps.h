// Reverse dependencies for submission-scoped resource freshness. The caller owns synchronization.
#ifndef FRESH_DEPS_H
#define FRESH_DEPS_H
#include <stddef.h>
#include <stdint.h>

typedef struct FreshDeps FreshDeps;
FreshDeps *fresh_deps_create(uint32_t regions, unsigned shift);
void fresh_deps_destroy(FreshDeps *d);
// Zero means allocation failure. Unsupported ranges get a permanently dirty node without region links.
uint32_t fresh_deps_add(FreshDeps *d, uintptr_t owner, uint64_t addr, uint64_t size);
void fresh_deps_remove(FreshDeps *d, uint32_t node);
void fresh_deps_mark(FreshDeps *d, uint32_t node);
void fresh_deps_mark_all(FreshDeps *d);
// Only the authoritative freshness check may certify a node. Unsupported ranges cannot be certified.
void fresh_deps_clean(FreshDeps *d, uint32_t node);
int fresh_deps_dirty(const FreshDeps *d, uint32_t node);
uintptr_t fresh_deps_owner(const FreshDeps *d, uint32_t node);
uint32_t fresh_deps_first(const FreshDeps *d);
uint32_t fresh_deps_next(const FreshDeps *d, uint32_t node);
// Sorted unique region IDs; valid until membership changes. Asking for this list never clears dirty nodes.
const uint32_t *fresh_deps_regions(FreshDeps *d, uint32_t *count);
// An untracked region notifies its consumers on every observation, even if its version did not change.
uint32_t fresh_deps_observe(FreshDeps *d, uint32_t region, uint32_t version, int tracked);
#endif
