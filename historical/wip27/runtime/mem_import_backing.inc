enum { HOST_STORAGE_NAMESPACE = 1 };
static RcBackingStore *host_backing_store;
static RcBackingMapId host_backing_map;
static int host_backing_failure;
static int host_backing_hint_trace;
static int host_backing_project_pages = 1;

struct MemBackingCapture {
    uint64_t address, size;
    uint32_t count;
    RcInterval intervals[];
};

// Host mapping transitions, qualification and snapshots all hold the existing host mapping lock.
static RcBackingResult host_backing_status(void) {
    return (RcBackingResult)__atomic_load_n(&host_backing_failure, __ATOMIC_ACQUIRE);
}

static void host_backing_note_failure(RcBackingResult result, const char *operation) {
    if (result == RC_BACKING_OK || host_backing_status() != RC_BACKING_OK) return;
    __atomic_store_n(&host_backing_failure, result, __ATOMIC_RELEASE);
    rt_log("memory: ordinary import backing unavailable after %s (%d)", operation, (int)result);
}

static void host_backing_init(void) {
    host_backing_hint_trace = rt_knob("BACKING_HINT_TRACE", "0") != 0;
    host_backing_project_pages = rt_knob("BACKING_PROJECT_PAGES", "1") != 0;
    const RcBackingConfig capacity = {16384, 1, 32768, 8192, 65536};
    host_backing_store = rc_backing_store_create(capacity);
    RcBackingResult result = host_backing_store ? rc_backing_storage_map_create(host_backing_store,
        HOST_STORAGE_NAMESPACE, 0, 0, RT_ADDRESS_LIMIT, &host_backing_map) : RC_BACKING_CAPACITY;
    host_backing_note_failure(result, "storage map creation");
}

static void host_backing_publish(uint64_t address, uint64_t size) {
    if (!size || host_backing_status() != RC_BACKING_OK) return;
    host_backing_note_failure(rc_backing_storage_map_publish(host_backing_store, host_backing_map, address, size),
                              "storage publication");
}

static void host_backing_invalidate(uint64_t address, uint64_t size) {
    if (!size || host_backing_status() != RC_BACKING_OK) return;
    uint64_t at = address, end = address + size;
    while (at < end) {
        RcInterval intervals[32];
        uint32_t count = 0;
        RcBackingResult result = rc_backing_map_intervals(host_backing_store, host_backing_map, at, end - at,
            intervals, sizeof intervals / sizeof intervals[0], &count);
        if (result != RC_BACKING_OK || !count) {
            host_backing_note_failure(result == RC_BACKING_OK ? RC_BACKING_STALE : result, "storage retirement query");
            return;
        }
        for (uint32_t i = 0; i < count; ++i)
            if (intervals[i].range.backing) rc_registry_range_gone(rc_registry_runtime(), intervals[i].range);
        at = intervals[count - 1].address + intervals[count - 1].range.size;
    }
    host_backing_note_failure(rc_backing_import_invalidate(host_backing_store, HOST_STORAGE_NAMESPACE, address, size),
                              "storage retirement");
}

RcBackingResult mem_backing_capture(uint64_t address, uint64_t size, MemBackingCapture **out) {
    *out = NULL;
    if (!size || address >= RT_ADDRESS_LIMIT || size > RT_ADDRESS_LIMIT - address) return RC_BACKING_INVALID;
    plat_mutex_lock_shared(&lock);
    uint32_t count = 0;
    RcBackingResult result = host_backing_status();
    if (result == RC_BACKING_OK)
        result = host_backing_store && readable_locked(address, size) ? rc_backing_map_intervals(host_backing_store,
            host_backing_map, address, size, NULL, 0, &count) : RC_BACKING_ABSENT;
    MemBackingCapture *capture = NULL;
    if (result == RC_BACKING_OK) {
        size_t bytes = sizeof *capture;
        const size_t entry_bytes = sizeof(RcInterval) + sizeof(RcBackingIntervalHint);
        if (count && count <= (SIZE_MAX - bytes) / entry_bytes)
            capture = malloc(bytes + (size_t)count * entry_bytes);
        if (!capture) result = count ? RC_BACKING_CAPACITY : RC_BACKING_ABSENT;
    }
    if (result == RC_BACKING_OK) {
        uint32_t copied = 0;
        uint64_t at = address;
        *capture = (MemBackingCapture){.address = address, .size = size, .count = count};
        RcBackingIntervalHint *hints = (RcBackingIntervalHint *)(capture->intervals + count);
        result = rc_backing_map_intervals_hinted(host_backing_store, host_backing_map, address, size,
            capture->intervals, hints, count, &copied);
        if (result == RC_BACKING_OK && copied != count) result = RC_BACKING_STALE;
        for (uint32_t i = 0; result == RC_BACKING_OK && i < copied; ++i) {
            const RcInterval *part = &capture->intervals[i];
            if (part->address != at || !part->mapping || !part->range.backing || !part->range.size ||
                part->range.size > address + size - at) result = RC_BACKING_ABSENT;
            else at += part->range.size;
        }
        if (result == RC_BACKING_OK && at != address + size) result = RC_BACKING_ABSENT;
    }
    plat_mutex_unlock_shared(&lock);
    if (result == RC_BACKING_OK) *out = capture;
    else free(capture);
    return result;
}

const RcInterval *mem_backing_intervals(const MemBackingCapture *capture, uint32_t *count) {
    *count = capture ? capture->count : 0;
    return capture ? capture->intervals : NULL;
}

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

typedef struct { uint64_t address, mapping; RcInterval interval; } BackingProjectPage;
static _Thread_local BackingProjectPage backing_project_pages[BACKING_PROJECT_RECEIPTS];
enum { BACKING_SHORT_EXACT, BACKING_SHORT_PAGE, BACKING_SHORT_SEED, BACKING_SHORT_FALLBACK, BACKING_SHORT_OUTCOMES };
static uint64_t backing_short_outcomes[BACKING_SHORT_OUTCOMES];

static void backing_project_clip(const RcInterval *page, uint64_t address, uint64_t size, RcInterval *out) {
    *out = (RcInterval){address, page->mapping,
        {page->range.backing, page->range.offset + (address - page->address), size}};
}

static void backing_project_remember(BackingProjectReceipt *receipt, uint64_t address, uint64_t size,
                                     uint64_t mapping, const RcInterval *intervals, uint32_t count) {
    receipt->address = address;
    receipt->size = size;
    receipt->mapping = mapping;
    receipt->count = count;
    memcpy(receipt->intervals, intervals, count * sizeof *intervals);
}

RcBackingResult mem_backing_project(uint64_t address, uint64_t size, RcInterval *out, uint32_t capacity,
                                    uint32_t *count) {
    *count = 0;
    if (!size || address >= RT_ADDRESS_LIMIT || size > RT_ADDRESS_LIMIT - address)
        return RC_BACKING_ABSENT;
    BackingProjectReceipt *receipt = out && capacity && size <= 8 * FRZ_SIZE ?
        &backing_projects[((address >> 4) ^ (address >> 12) ^ (address >> 21) ^ size) &
                          (BACKING_PROJECT_RECEIPTS - 1)] : NULL;
    const uint64_t page_address = address & ~(PAGE - 1);
    const int page_candidate = receipt && (size == 4 || size == 16) &&
        PAGE <= RT_ADDRESS_LIMIT - page_address && size <= PAGE - (address - page_address);
    static _Thread_local uint32_t short_sample;
    const int sample = page_candidate && host_backing_hint_trace && !(++short_sample & 255u);
    if (receipt && receipt->address == address && receipt->size == size &&
        receipt->count && receipt->count <= capacity &&
        mem_mapping_range_unchanged(address, size, receipt->mapping) &&
        host_backing_status() == RC_BACKING_OK) {
        memcpy(out, receipt->intervals, receipt->count * sizeof *out);
        *count = receipt->count;
        if (sample) __atomic_fetch_add(&backing_short_outcomes[BACKING_SHORT_EXACT], 1, __ATOMIC_RELAXED);
        return RC_BACKING_OK;
    }
    BackingProjectPage *page = page_candidate && host_backing_project_pages ?
        &backing_project_pages[((address >> 12) ^ (address >> 21)) & (BACKING_PROJECT_RECEIPTS - 1)] : NULL;
    if (page && page->address == page_address && mem_mapping_range_unchanged(address, size, page->mapping)) {
        if (page->interval.mapping && host_backing_status() == RC_BACKING_OK) {
            backing_project_clip(&page->interval, address, size, out);
            backing_project_remember(receipt, address, size, page->mapping, out, 1);
            *count = 1;
            if (sample) __atomic_fetch_add(&backing_short_outcomes[BACKING_SHORT_PAGE], 1, __ATOMIC_RELAXED);
            return RC_BACKING_OK;
        }
        // A previous full-page lookup found a hole or split. Retry the exact range on those pages.
        page = NULL;
    }
    plat_mutex_lock_shared(&lock);
    RcBackingResult result = host_backing_status();
    if (result == RC_BACKING_OK && page) {
        RcInterval cover;
        uint32_t covered = 0;
        const RcBackingResult found = rc_backing_map_intervals(host_backing_store, host_backing_map,
            page_address, PAGE, &cover, 1, &covered);
        const uint64_t mapping = mem_mapping_serial();
        *page = (BackingProjectPage){.address = page_address, .mapping = mapping};
        // Only the backing map can certify the whole page, including the bytes preceding this request.
        if (found == RC_BACKING_OK && covered == 1 && cover.address == page_address && cover.mapping &&
            cover.range.backing && cover.range.size == PAGE) {
            page->interval = cover;
            backing_project_clip(&cover, address, size, out);
            *count = 1;
            if (sample) __atomic_fetch_add(&backing_short_outcomes[BACKING_SHORT_SEED], 1, __ATOMIC_RELAXED);
        }
    }
    if (result == RC_BACKING_OK && !*count) {
        if (sample) __atomic_fetch_add(&backing_short_outcomes[BACKING_SHORT_FALLBACK], 1, __ATOMIC_RELAXED);
        result = rc_backing_map_intervals(host_backing_store, host_backing_map, address, size,
                                           out, capacity, count);
    }
    if (result == RC_BACKING_OK && (!*count ||
        out[*count - 1].address + out[*count - 1].range.size != address + size)) result = RC_BACKING_CAPACITY;
    if (receipt && result == RC_BACKING_OK && *count <= BACKING_PROJECT_INTERVALS) {
        uint64_t at = address;
        for (uint32_t i = 0; i < *count; i++) {
            if (!out[i].mapping || !out[i].range.backing || !out[i].range.size || out[i].address != at) break;
            at += out[i].range.size;
        }
        if (at == address + size)
            backing_project_remember(receipt, address, size, mem_mapping_serial(), out, *count);
    }
    plat_mutex_unlock_shared(&lock);
    return result;
}

int mem_backing_current_range(const MemBackingCapture *capture, uint64_t address, uint64_t size) {
    if (!capture || !size || address < capture->address || address - capture->address > capture->size ||
        size > capture->size - (address - capture->address)) return 0;
    plat_mutex_lock_shared(&lock);
    int current = host_backing_status() == RC_BACKING_OK && readable_locked(address, size) &&
        rc_backing_map_intervals_current_hinted(host_backing_store, host_backing_map, capture->intervals,
            (const RcBackingIntervalHint *)(capture->intervals + capture->count), capture->count, address, size,
            host_backing_hint_trace);
    plat_mutex_unlock_shared(&lock);
    return current;
}

void mem_backing_release(MemBackingCapture **capture) {
    free(*capture);
    *capture = NULL;
}

static void host_backing_report(uint64_t frame) {
    if (!host_backing_hint_trace) return;
    RcBackingIntervalStats stats = rc_backing_interval_stats(host_backing_store);
    if (stats.hits || stats.misses)
        rt_log("backing interval hints: frame=%llu hits=%llu misses=%llu first_hit_captured_hops=%llu",
               (unsigned long long)frame, (unsigned long long)stats.hits, (unsigned long long)stats.misses,
               (unsigned long long)stats.first_hit_captured_hops);
    uint64_t short_counts[BACKING_SHORT_OUTCOMES];
    for (unsigned i = 0; i < BACKING_SHORT_OUTCOMES; ++i)
        short_counts[i] = __atomic_load_n(&backing_short_outcomes[i], __ATOMIC_RELAXED);
    if (short_counts[BACKING_SHORT_EXACT] || short_counts[BACKING_SHORT_PAGE] ||
        short_counts[BACKING_SHORT_SEED] || short_counts[BACKING_SHORT_FALLBACK])
        rt_log("backing short projection frame=%llu exact=%llu page_hits=%llu page_seeds=%llu fallback=%llu",
            (unsigned long long)frame, (unsigned long long)short_counts[BACKING_SHORT_EXACT],
            (unsigned long long)short_counts[BACKING_SHORT_PAGE], (unsigned long long)short_counts[BACKING_SHORT_SEED],
            (unsigned long long)short_counts[BACKING_SHORT_FALLBACK]);
}
