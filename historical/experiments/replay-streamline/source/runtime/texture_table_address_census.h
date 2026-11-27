#pragma once

// Shadows a narrow journal transformation. The ordinary visitor always sees the original events.
enum {
    TABLE_ADDRESS_OTHER,
    TABLE_ADDRESS_RELEASE,
    TABLE_ADDRESS_TAKEBACK_SAME,
    TABLE_ADDRESS_TAKEBACK_REPLACED,
    TABLE_ADDRESS_TAKEBACK_OTHER,
    TABLE_ADDRESS_CENSUS_LIMIT = 64,
};

typedef struct {
    uint64_t address, release;
    unsigned kind;
} TableAddressEvent;

typedef struct {
    uint64_t windows, large_windows, releases, takebacks, adjacent, replaced;
    uint64_t same, candidate_visits, visited;
    uint64_t full_proofs, shared_proofs, shared_serials;
} TableAddressCensus;

static void table_address_census_drain(TableAddressCensus *stats, const TableAddressEvent *ring,
                                       uint64_t capacity, uint64_t start, uint64_t end) {
    if (start == end) return;
    ++stats->windows;
    if (end - start > TABLE_ADDRESS_CENSUS_LIMIT) {
        ++stats->large_windows;
        return;
    }
    struct { uint64_t address; unsigned pair, other; } addresses[TABLE_ADDRESS_CENSUS_LIMIT] = {0};
    unsigned count = 0;
    for (uint64_t pos = start + 1; pos <= end; ++pos) {
        const TableAddressEvent event = ring[pos % capacity];
        unsigned slot = 0;
        while (slot < count && addresses[slot].address != event.address) ++slot;
        if (slot == count) addresses[count++].address = event.address;

        if (event.kind == TABLE_ADDRESS_RELEASE) ++stats->releases;
        if (event.kind >= TABLE_ADDRESS_TAKEBACK_SAME) {
            ++stats->takebacks;
            stats->replaced += event.kind == TABLE_ADDRESS_TAKEBACK_REPLACED;
        }
        if (event.kind == TABLE_ADDRESS_RELEASE && pos < end) {
            const TableAddressEvent next = ring[(pos + 1) % capacity];
            // The takeback carries the release event from the resident object itself. An
            // equal address or legacy bucket generation cannot pair distinct residents.
            if (next.kind >= TABLE_ADDRESS_TAKEBACK_SAME && next.release == pos &&
                next.address == event.address) {
                ++stats->adjacent;
                if (next.kind == TABLE_ADDRESS_TAKEBACK_SAME) {
                    ++stats->same;
                    ++stats->takebacks;
                    addresses[slot].pair = 1;
                    ++pos;
                    continue;
                }
            }
        }
        addresses[slot].other = 1;
    }
    stats->visited += count;
    for (unsigned i = 0; i < count; ++i)
        stats->candidate_visits += addresses[i].pair && !addresses[i].other;
}
