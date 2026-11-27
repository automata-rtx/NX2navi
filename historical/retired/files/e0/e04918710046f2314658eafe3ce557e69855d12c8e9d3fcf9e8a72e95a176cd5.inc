typedef struct {
    uint64_t address, size, mapping, protection;
    int readable;
} ReadableReceipt;

enum { READABLE_RECEIPTS = 512 };
// The receipt answers the same metadata query as readable_locked. It grants no host read or
// lifetime, and is used only for guest mappings whose transitions publish the regional clocks.
static _Thread_local ReadableReceipt readable_receipts[READABLE_RECEIPTS];

int mem_readable(uint64_t a, uint64_t n) {
    if (!n) return 1;
    if (a >= RT_ADDRESS_LIMIT || n > RT_ADDRESS_LIMIT - a) return 0;
    const int ordinary = n <= 8 * FRZ_SIZE && (inside(a, n, L.heap) || inside(a, n, L.alias));
    ReadableReceipt *receipt = ordinary ?
        &readable_receipts[((a >> 12) ^ (a >> 21) ^ (n >> 6)) & (READABLE_RECEIPTS - 1)] : NULL;
    if (receipt && receipt->address == a && receipt->size == n &&
        mem_mapping_range_unchanged(a, n, receipt->mapping) &&
        mem_protection_range_unchanged(a, n, receipt->protection)) return receipt->readable;
    plat_mutex_lock_shared(&lock);
    const uint64_t protection = receipt ? mem_protection_serial() : 0;
    int ok = readable_locked(a, n);
    if (receipt && mem_protection_range_unchanged(a, n, protection))
        *receipt = (ReadableReceipt){a, n, mem_mapping_serial(), protection, ok};
    plat_mutex_unlock_shared(&lock);
    return ok;
}

// mem_readable for a read that takes a while on another thread than the guest's: with 1 the range stays mapped until
// mem_read_release, as unmapping it (UnmapPhysicalMemory, a smaller heap, a moved stack) waits for the lock. A pool
// slot's storage the game has just released could otherwise be decommitted halfway through the copy (a texture
// upload faulted that way in tex_bl_copy). In between, the caller takes no lock of this file (mem_query, mem_readable
// and the mapping calls would wait for themselves). 0: not readable, and nothing held.
int mem_read_hold(uint64_t a, uint64_t n) {
    plat_mutex_lock_shared(&lock);
    if (readable_locked(a, n)) return 1;
    plat_mutex_unlock_shared(&lock);
    return 0;
}

void mem_read_release(void) { plat_mutex_unlock_shared(&lock); }

enum { BACKING_PROJECT_RECEIPTS = 128, BACKING_PROJECT_INTERVALS = 2 };
typedef struct {
    uint64_t address, size, mapping;
    uint32_t count;
    RcInterval intervals[BACKING_PROJECT_INTERVALS];
} BackingProjectReceipt;

// Complete finite projections carry numeric identities only. The caller still acquires and
// validates its own source or writer lifetime; changing a mapping publishes before it retires
// any identity within the affected range.
static _Thread_local BackingProjectReceipt backing_projects[BACKING_PROJECT_RECEIPTS];

RcBackingResult mem_backing_project(uint64_t address, uint64_t size, RcInterval *out, uint32_t capacity,
                                    uint32_t *count) {
    *count = 0;
    if (!size || address >= RT_ADDRESS_LIMIT || size > RT_ADDRESS_LIMIT - address)
        return RC_BACKING_ABSENT;
    BackingProjectReceipt *receipt = out && capacity && size <= 8 * FRZ_SIZE ?
        &backing_projects[((address >> 4) ^ (address >> 12) ^ (address >> 21) ^ size) &
                          (BACKING_PROJECT_RECEIPTS - 1)] : NULL;
    if (receipt && receipt->address == address && receipt->size == size &&
        receipt->count && receipt->count <= capacity &&
        mem_mapping_range_unchanged(address, size, receipt->mapping) &&
        host_backing_status() == RC_BACKING_OK) {
        memcpy(out, receipt->intervals, receipt->count * sizeof *out);
        *count = receipt->count;
        return RC_BACKING_OK;
    }
    plat_mutex_lock_shared(&lock);
    RcBackingResult result = host_backing_status();
    if (result == RC_BACKING_OK)
        result = rc_backing_map_intervals(host_backing_store, host_backing_map, address, size,
                                           out, capacity, count);
    if (result == RC_BACKING_OK && (!*count ||
        out[*count - 1].address + out[*count - 1].range.size != address + size)) result = RC_BACKING_CAPACITY;
    if (receipt && result == RC_BACKING_OK && *count <= BACKING_PROJECT_INTERVALS) {
        uint64_t at = address;
        for (uint32_t i = 0; i < *count; i++) {
            if (!out[i].mapping || !out[i].range.backing || !out[i].range.size || out[i].address != at) break;
            at += out[i].range.size;
        }
        if (at == address + size) {
            receipt->address = address;
            receipt->size = size;
            receipt->mapping = mem_mapping_serial();
            receipt->count = *count;
            memcpy(receipt->intervals, out, *count * sizeof *out);
        }
    }
    plat_mutex_unlock_shared(&lock);
    return result;
}


