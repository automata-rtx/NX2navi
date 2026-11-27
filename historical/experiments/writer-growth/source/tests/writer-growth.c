#include <assert.h>
#include <stdio.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#include "../runtime/resource_core_registry.c"

int main(void) {
    enum { INITIAL = 8192, BATCH = 8300 };
    RcRegistry *r = registry_create((RcRegistryConfig){32, INITIAL, 4}, 1u << 26);
    assert(r && r->writer_slots == INITIAL);
    Writer *base = r->writers;
    uint32_t *scratch = r->scratch;
    RcRegistryWrite *tickets = calloc(INITIAL + 1 + BATCH, sizeof *tickets);
    RcRegistryWriteExtent *extents = calloc(BATCH, sizeof *extents);
    assert(tickets && extents);
    for (uint32_t i = 0; i <= INITIAL; i++) {
        RcSourceRange range = {1, (uint64_t)i * 32, 16};
        assert(rc_registry_write_begin(r, range, RC_REGISTRY_BUFFER, &tickets[i]) == RC_REGISTRY_OK);
    }
    assert(r->writer_slots == INITIAL * 2 && r->writers == base && r->scratch == scratch);
    assert(!writer_of(r, (RcRegistryWrite){1,r->writer_slots + 1}));
    for (uint32_t i = 0; i < BATCH; i++)
        extents[i] = (RcRegistryWriteExtent){{6, (uint64_t)i * 32, 16},RC_REGISTRY_BUFFER};
    assert(rc_registry_write_begin_extents(r, extents, BATCH, (RcRegistryPosition){0},
                                           tickets + INITIAL + 1) == RC_REGISTRY_OK);
    assert(r->writer_slots == INITIAL * 4 && r->writers == base && r->scratch == scratch);
    assert(!r->stats.fail_closed && !r->stats.writer_refusals);
    for (uint32_t i = 0; i <= INITIAL; ++i) {
        assert(rc_registry_write_submit(r, tickets[i], 1) == RC_REGISTRY_OK);
        assert(rc_registry_write_complete(r, tickets[i], 1) == RC_REGISTRY_OK);
    }
    assert(rc_registry_write_cancel_extents(r, tickets + INITIAL + 1, BATCH) == RC_REGISTRY_OK);
    assert(rc_registry_write_cancel(r, tickets[0]) == RC_REGISTRY_STALE);
    assert(!r->stats.writers && !r->stats.fail_closed && !r->stats.writer_refusals);
    RcRegistryWrite reused;
    assert(rc_registry_write_begin(r, extents[0].range, RC_REGISTRY_BUFFER, &reused) == RC_REGISTRY_OK);
    assert(reused.id != tickets[0].id && r->writer_slots == INITIAL * 4);
    assert(rc_registry_write_cancel(r, reused) == RC_REGISTRY_OK);
    printf("%u outstanding; %u completed; %u canceled; slots %u; writer bytes %zu; base stable; stale/reuse passed\n",
           INITIAL + 1 + BATCH, INITIAL + 1, BATCH, r->writer_slots, sizeof(Writer));
    free(tickets); free(extents); rc_registry_destroy(r);
    return 0;
}
