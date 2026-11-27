#include <assert.h>
#include <stdio.h>
#include <windows.h>

static int memory_admitted = 1;
static void *fail_commit;

static WINBOOL fixture_memory_status(LPMEMORYSTATUSEX memory) {
    memory->ullAvailPageFile = memory->ullAvailPhys = memory_admitted ? (1ULL << 40) : 0;
    return TRUE;
}

static LPVOID fixture_alloc(LPVOID address, SIZE_T size, DWORD type, DWORD protect) {
    if (address && address == fail_commit && type == MEM_COMMIT) return NULL;
    return VirtualAlloc(address, size, type, protect);
}

#undef GlobalMemoryStatusEx
#define GlobalMemoryStatusEx fixture_memory_status
#define VirtualAlloc fixture_alloc
#define RC_REGISTRY_SINGLE_THREADED 1
#include "../source/runtime/resource_core_registry.c"

#define OK(call) assert((call) == RC_REGISTRY_OK)

static void reserve_and_visibility(void) {
    enum { INITIAL = 8192, HIGH = INITIAL * 3 / 4 };
    RcRegistry *r = registry_create((RcRegistryConfig){16, INITIAL, 4}, WRITER_RESERVE_HARD);
    assert(r);
    Writer *base = r->writers;
    uint32_t *scratch = r->scratch;
    RcRegistryHandle overlap, disjoint;
    OK(rc_registry_source(r, 1, (RcSourceRange){1, 0, 16}, &overlap));
    OK(rc_registry_source(r, 2, (RcSourceRange){2, 0, 16}, &disjoint));
    RcRegistryWrite *tickets = calloc(WRITER_RESERVE_SOFT, sizeof *tickets);
    assert(tickets);
    RcRegistryObservation observed;
    for (uint32_t i = 0; i < HIGH; ++i)
        OK(rc_registry_write_begin(r, (RcSourceRange){1, i * 32ULL, 16}, RC_REGISTRY_BUFFER, &tickets[i]));
    assert(rc_registry_writer_headroom_low(r));
    assert(rc_registry_observe(r, overlap, 1, &observed) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_observe(r, disjoint, 1, &observed));

    memory_admitted = 0;
    assert(rc_registry_writer_relieve_pressure(r) == WRITER_PRESSURE_DRAIN);
    assert(r->writer_slots == INITIAL && r->writers == base && r->scratch == scratch);
    memory_admitted = 1;
    fail_commit = base;
    assert(rc_registry_writer_relieve_pressure(r) == WRITER_PRESSURE_DRAIN);
    assert(r->writer_slots == INITIAL && r->writers == base && r->scratch == scratch);
    MEMORY_BASIC_INFORMATION info;
    assert(VirtualQuery(r->scratch + INITIAL, &info, sizeof info) && info.State == MEM_RESERVE);
    fail_commit = NULL;

    assert(rc_registry_writer_relieve_pressure(r) == WRITER_PRESSURE_GROWN);
    assert(r->writer_slots == INITIAL * 2 && r->writers == base && r->scratch == scratch);
    assert(rc_registry_writer_headroom_low(r));  // Original cutoff is preserved for outstanding results.
    assert(rc_registry_writer_relieve_pressure(r) == WRITER_PRESSURE_ROOM);
    assert(rc_registry_observe(r, overlap, 1, &observed) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_submit(r, tickets[0], 2));
    assert(rc_registry_observe(r, overlap, 1, &observed) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_write_complete(r, tickets[0], 1));
    OK(rc_registry_observe(r, overlap, 3, &observed));
    assert(!rc_registry_writer_headroom_low(r));
    assert(rc_registry_write_cancel(r, tickets[0]) == RC_REGISTRY_STALE);

    for (uint32_t i = HIGH; r->stats.writers < INITIAL * 3 / 2; ++i)
        OK(rc_registry_write_begin(r, (RcSourceRange){1, i * 32ULL, 16}, RC_REGISTRY_BUFFER, &tickets[i]));
    assert(rc_registry_writer_relieve_pressure(r) == WRITER_PRESSURE_GROWN);
    assert(r->writer_slots == WRITER_RESERVE_SOFT);
    for (uint32_t i = INITIAL * 3 / 2 + 1; r->stats.writers < WRITER_RESERVE_SOFT * 3 / 4; ++i)
        OK(rc_registry_write_begin(r, (RcSourceRange){1, i * 32ULL, 16}, RC_REGISTRY_BUFFER, &tickets[i]));
    assert(rc_registry_writer_relieve_pressure(r) == WRITER_PRESSURE_DRAIN);
    assert(!writer_room(r, WRITER_RESERVE_HARD, 0));
    assert(r->writer_slots == WRITER_RESERVE_SOFT && !r->stats.fail_closed && !r->stats.writer_refusals);
    printf("reserve %u/%u slots, stride %zu bytes, stable tickets, denied/rollback, exact completed read\n",
           WRITER_RESERVE_SOFT, WRITER_RESERVE_HARD, sizeof(Writer) + sizeof(uint32_t));
    free(tickets);
    rc_registry_destroy(r);
}

static void fixed_and_completed_frontier(void) {
    RcRegistry *r = rc_registry_create((RcRegistryConfig){16, 4, 4});
    assert(r);
    RcRegistryWrite writers[4];
    for (unsigned i = 0; i < 3; ++i)
        OK(rc_registry_write_begin(r, (RcSourceRange){1, 32 * i, 16}, RC_REGISTRY_BUFFER, &writers[i]));
    assert(rc_registry_writer_relieve_pressure(r) == WRITER_PRESSURE_DRAIN && r->writer_slots == 4);
    OK(rc_registry_write_cancel(r, writers[2]));
    assert(rc_registry_writer_relieve_pressure(r) == WRITER_PRESSURE_ROOM && r->writer_slots == 4);
    rc_registry_destroy(r);

    VkWriterCompletedPrefix proof = {17, 3, 79};
    assert(!vk_writer_completed_prefix_take(&proof, 18, 3));
    assert(!vk_writer_completed_prefix_take(&proof, 17, 4));
    assert(vk_writer_completed_prefix_take(&proof, 17, 3) == 79);
    assert(!vk_writer_completed_prefix_take(&proof, 17, 3));
    puts("fixed capacity and single-use scene/epoch frontier passed");
}

int main(void) {
    reserve_and_visibility();
    fixed_and_completed_frontier();
    return 0;
}
