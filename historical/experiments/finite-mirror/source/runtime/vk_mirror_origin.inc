// A mirroring copy has actual recorded ranges and the disposition of the part which owns it.
// Completed or earlier handed copies collapse into the current mirror's physical origin; no
// historical copy or per-draw payload remains resident merely to certify unchanged GPU bytes.
typedef struct MirrorCopyFact {
    struct MirrorCopyFact *next, *prologue_next;
    PoolRec *pool;
    TextureEffectPart *part;
    struct MirrorOriginSpan *spans;
    uint64_t incarnation, source_generation;
    uint32_t count, capacity, submission, trace_head;
    uint8_t sources, coherent;
} MirrorCopyFact;

enum { MIRROR_SOURCE_IMPORT = 1, MIRROR_SOURCE_SNAPSHOT = 2 };
typedef struct MirrorOriginSpan { uint64_t begin, end; } MirrorOriginSpan;
static PlatMutex mirror_origin_lock = PLAT_MUTEX_INIT;
static MirrorCopyFact *mirror_prologue_facts;

#include "vk_mirror_word_trace.inc"

static void mirror_fact_release(MirrorCopyFact *fact) {
    if (fact->trace_head) mirror_word_finish_fact(fact);
    vk_texture_effect_part_release(fact->part);
    free(fact->spans);
    free(fact);
}

static int mirror_span_add(MirrorOriginSpan **spans, uint32_t *count, uint32_t *capacity,
                           uint64_t begin, uint64_t end) {
    uint32_t first = *count;
    while (first && (*spans)[first - 1].end >= begin) first--;
    uint32_t last = first;
    while (last < *count && (*spans)[last].begin <= end) {
        const MirrorOriginSpan span = (*spans)[last++];
        if (span.begin < begin) begin = span.begin;
        if (span.end > end) end = span.end;
    }
    if (first == last && *count == *capacity) {
        const uint32_t next = *capacity ? *capacity * 2 : 8;
        if (next <= *capacity) return 0;
        MirrorOriginSpan *grown = realloc(*spans, (size_t)next * sizeof **spans);
        if (!grown) return 0;
        *spans = grown;
        *capacity = next;
    }
    memmove(*spans + first + 1, *spans + last, (*count - last) * sizeof **spans);
    (*spans)[first] = (MirrorOriginSpan){begin, end};
    *count = *count - (last - first) + 1;
    return 1;
}

static int mirror_span_remove(MirrorOriginSpan **spans, uint32_t *count, uint32_t *capacity,
                              uint64_t begin, uint64_t end) {
    for (uint32_t i = 0; i < *count;) {
        MirrorOriginSpan span = (*spans)[i];
        if (span.end <= begin) { ++i; continue; }
        if (span.begin >= end) break;
        if (span.begin < begin && span.end > end) {
            (*spans)[i].end = begin;
            return mirror_span_add(spans, count, capacity, end, span.end);
        }
        if (span.begin < begin) { (*spans)[i++].end = begin; continue; }
        if (span.end > end) { (*spans)[i].begin = end; break; }
        memmove(*spans + i, *spans + i + 1, (--*count - i) * sizeof **spans);
    }
    return 1;
}

static int mirror_spans_overlap(const MirrorOriginSpan *spans, uint32_t count, uint64_t begin, uint64_t end) {
    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (spans[mid].end <= begin) lo = mid + 1;
        else hi = mid;
    }
    return lo < count && begin < end && spans[lo].begin < end;
}

static void mirror_origin_reset(PoolRec *pool) {
    plat_mutex_lock(&mirror_origin_lock);
    __atomic_store_n(&pool->mirror_word_head, 0, __ATOMIC_RELEASE);
    while (pool->mirror_origin_facts) {
        MirrorCopyFact *fact = pool->mirror_origin_facts;
        pool->mirror_origin_facts = fact->next;
        mirror_fact_release(fact);
    }
    free(pool->mirror_origin_dirty);
    free(pool->mirror_origin_unknown);
    pool->mirror_origin_dirty = NULL;
    pool->mirror_origin_unknown = NULL;
    pool->mirror_origin_dirty_count = pool->mirror_origin_dirty_capacity = 0;
    pool->mirror_origin_unknown_count = pool->mirror_origin_unknown_capacity = 0;
    pool->mirror_origin_unknown_sub = 0;
    pool->mirror_origin_full = 0;
    pool->mirror_origin_broken = 0;
    pool->mirror_origin_synced = 0;
    pool->mirror_origin_graphics = (RcRegistryGraphicsStamp){0};
    pool->mirror_origin_generation = 0;
    plat_mutex_unlock(&mirror_origin_lock);
}

static void mirror_origin_unknown(PoolRec *pool, uint64_t offset, uint64_t bytes) {
    if (!pool->host_backing || !bytes) return;
    plat_mutex_lock(&mirror_origin_lock);
    pool->mirror_origin_unknown_sub = msub;
    if (!mirror_span_add(&pool->mirror_origin_unknown, &pool->mirror_origin_unknown_count,
                         &pool->mirror_origin_unknown_capacity, offset, offset + bytes)) pool->mirror_origin_broken = 1;
    plat_mutex_unlock(&mirror_origin_lock);
}

static void mirror_origin_dirty(PoolRec *pool, uint64_t offset, uint64_t bytes) {
    if (!pool->host_backing) return;
    const uint64_t limit = pool->import_hi - pool->import_lo;
    if (offset >= limit) return;
    if (bytes > limit - offset) bytes = limit - offset;
    plat_mutex_lock(&mirror_origin_lock);
    if (!mirror_span_add(&pool->mirror_origin_dirty, &pool->mirror_origin_dirty_count,
                        &pool->mirror_origin_dirty_capacity, offset, offset + bytes)) pool->mirror_origin_broken = 1;
    plat_mutex_unlock(&mirror_origin_lock);
}

static void mirror_origin_queue(PoolRec *pool) {
    if (!pool->host_backing) return;
    plat_mutex_lock(&mirror_origin_lock);
    pool->mirror_origin_synced = msub;
    plat_mutex_unlock(&mirror_origin_lock);
}

static void mirror_origin_record(PoolRec *pool, uint64_t offset, uint64_t bytes, unsigned source) {
    if (!pool->host_backing) return;
    const int mapped = mem_backing_current_range(pool->host_backing, pool->import_lo + offset, bytes);
    plat_mutex_lock(&mirror_origin_lock);
    MirrorCopyFact *fact = pool->mirror_origin_recording;
    if (!fact) {
        fact = calloc(1, sizeof *fact);
        if (fact) {
            *fact = (MirrorCopyFact){.pool = pool, .incarnation = pool->mirror_incarnation, .coherent = 1, .submission = msub,
                .source_generation = pool->mgen, .prologue_next = mirror_prologue_facts};
            vk_regular_device_owner_retain(pool, REGULAR_STORAGE_NATIVE_MIRROR);
            mirror_prologue_facts = pool->mirror_origin_recording = fact;
        } else pool->mirror_origin_broken = 1;
    }
    if (fact) {
        fact->sources |= source;
        // The import copy runs on the graphics queue, behind older writes and before this part's body.
        // A CPU snapshot still requires completed CPU visibility before taking its bytes.
        const int source_ready = source == MIRROR_SOURCE_IMPORT || pool->wb_fence <= vk_sync_fence_done();
        fact->coherent &= mapped && !pool->wb_kept && source_ready;
        if (!mirror_span_add(&fact->spans, &fact->count, &fact->capacity, offset, offset + bytes))
            pool->mirror_origin_broken = 1;
        if (__atomic_load_n(&pool->mirror_word_head, __ATOMIC_RELAXED))
            mirror_word_copy(pool, fact, offset, offset + bytes, source);
    }
    plat_mutex_unlock(&mirror_origin_lock);
}

static void mirror_origin_trace(const PoolRec *pool, const MirrorCopyFact *fact, RcRegistryGraphicsStamp stamp, int full) {
    static uint32_t lines;
    if (!rt_knob("MIRROR_ORIGIN_TRACE", "0") || __atomic_add_fetch(&lines, 1, __ATOMIC_RELAXED) > 64) return;
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < fact->count; ++i) bytes += fact->spans[i].end - fact->spans[i].begin;
    rt_log("mirror-origin: copy queue=%llu allocation=%llu incarnation=%llu size=%llu "
           "ranges=%u first_offset=%llu last_end=%llu copied=%llu full=%d coherent=%u generation=%llu sources=%u queue_epoch=%llu part=%llu",
        (unsigned long long)stamp.point, (unsigned long long)pool->native_publication,
        (unsigned long long)fact->incarnation, (unsigned long long)(pool->import_hi - pool->import_lo),
        fact->count, (unsigned long long)(fact->count ? fact->spans[0].begin : 0),
        (unsigned long long)(fact->count ? fact->spans[fact->count - 1].end : 0), (unsigned long long)bytes,
        full, fact->coherent, (unsigned long long)fact->source_generation, fact->sources,
        (unsigned long long)stamp.epoch, (unsigned long long)stamp.part);
}

static int mirror_origin_collect_locked(PoolRec *pool, uint64_t begin, uint64_t end) {
    int pending = 0;
    for (MirrorCopyFact **link = &pool->mirror_origin_facts; *link;) {
        MirrorCopyFact *fact = *link;
        RcRegistryGraphicsStamp stamp;
        const int stage = vk_texture_effect_part_status(fact->part, &stamp);
        if (!stage) {
            pending |= mirror_spans_overlap(fact->spans, fact->count, begin, end);
            link = &fact->next;
            continue;
        }
        *link = fact->next;
        const int ordered = stage > 0 && stamp.epoch == vk_sync_graphics_queue_epoch() && stamp.point && stamp.part;
        if (fact->incarnation != pool->mirror_incarnation ||
            (stage > 0 && (!ordered || stamp.point < pool->mirror_origin_graphics.point)))
            pool->mirror_origin_broken = 1;
        else if (ordered) {
            const int full = fact->count == 1 && !fact->spans[0].begin &&
                fact->spans[0].end == pool->import_hi - pool->import_lo;
            pool->mirror_origin_full |= full;
            pool->mirror_origin_graphics = stamp;
            pool->mirror_origin_generation = fact->source_generation;
            mirror_origin_trace(pool, fact, stamp, full);
        }
        for (uint32_t i = 0; i < fact->count; ++i) {
            const MirrorOriginSpan span = fact->spans[i];
            const int known = ordered && fact->coherent;
            if (known && (int32_t)(fact->submission - pool->mirror_origin_unknown_sub) < 0) continue;
            const int updated = (known ? mirror_span_remove : mirror_span_add)(&pool->mirror_origin_unknown,
                &pool->mirror_origin_unknown_count, &pool->mirror_origin_unknown_capacity, span.begin, span.end);
            if (!updated) pool->mirror_origin_broken = 1;
        }
        mirror_fact_release(fact);
    }
    return pending;
}

void vk_mem_mirror_part_seal(uint64_t fence) {
    while (mirror_prologue_facts) {
        MirrorCopyFact *fact = mirror_prologue_facts;
        mirror_prologue_facts = fact->prologue_next;
        PoolRec *pool = fact->pool;
        fact->part = vk_texture_effect_part_reference(fence);
        vk_regular_buffer_part_use(fence, pool, REGULAR_STORAGE_NATIVE_MIRROR, pool->mbuf);
        plat_mutex_lock(&mirror_origin_lock);
        mirror_origin_collect_locked(pool, 0, 0);
        pool->mirror_origin_recording = NULL;
        for (uint32_t i = 0, j = 0; i < pool->mirror_origin_dirty_count; ++i) {
            const MirrorOriginSpan span = pool->mirror_origin_dirty[i];
            while (j < fact->count && fact->spans[j].end <= span.begin) ++j;
            if (j == fact->count || fact->spans[j].begin > span.begin || fact->spans[j].end < span.end)
                pool->mirror_origin_broken = 1;
        }
        pool->mirror_origin_dirty_count = 0;
        if (fact->part && fact->incarnation == pool->mirror_incarnation) {
            MirrorCopyFact **tail = &pool->mirror_origin_facts;
            while (*tail) tail = &(*tail)->next;
            *tail = fact;
        } else {
            pool->mirror_origin_broken = 1;
            mirror_fact_release(fact);
        }
        plat_mutex_unlock(&mirror_origin_lock);
        vk_regular_device_owner_release(pool, REGULAR_STORAGE_NATIVE_MIRROR);
    }
}

static VkRegularMirrorOrigin mirror_origin_status(PoolRec *pool, VkRegularDeviceRead *read) {
    const uint64_t begin = read->descriptor.offset, end = begin + read->descriptor.range;
    plat_mutex_lock(&mirror_origin_lock);
    const int pending = mirror_origin_collect_locked(pool, begin, end);
    const int dirty = mirror_spans_overlap(pool->mirror_origin_dirty, pool->mirror_origin_dirty_count, begin, end);
    const int unknown = mirror_spans_overlap(pool->mirror_origin_unknown, pool->mirror_origin_unknown_count, begin, end);
    VkRegularMirrorOrigin result = REGULAR_MIRROR_COPY_PENDING;
    if (unknown || pool->mirror_origin_broken || pool->mirror_origin_synced != msub ||
        pool->mirror_incarnation != read->incarnation) result = REGULAR_MIRROR_HISTORY_GAP;
    else if (!pending && !dirty && pool->mirror_origin_full &&
             pool->mirror_origin_graphics.epoch == vk_sync_graphics_queue_epoch()) {
        result = REGULAR_MIRROR_READY;
        read->origin = pool->mirror_origin_graphics;
        read->source_generation = pool->mirror_origin_generation;
    }
    plat_mutex_unlock(&mirror_origin_lock);
    return result;
}

// Observe the same four-byte coverage without collapsing live copy facts or changing render state.
static VkMirrorWordTrace mirror_origin_trace_word(PoolRec *pool, const VkRegularDeviceRead *read) {
    const uint64_t begin = read->descriptor.offset, end = begin + 4;
    const uint64_t epoch = vk_sync_graphics_queue_epoch();
    plat_mutex_lock(&mirror_origin_lock);
    const int dirty = mirror_spans_overlap(pool->mirror_origin_dirty, pool->mirror_origin_dirty_count, begin, end);
    uint8_t unknown = 0;
    for (uint32_t i = 0; i < pool->mirror_origin_unknown_count; ++i) {
        const MirrorOriginSpan span = pool->mirror_origin_unknown[i];
        unknown |= mirror_word_mask(begin, span.begin, span.end);
    }
    int full = pool->mirror_origin_full, pending = 0;
    int gap = pool->mirror_origin_broken || pool->mirror_origin_synced != msub || pool->mirror_incarnation != read->incarnation;
    RcRegistryGraphicsStamp last = pool->mirror_origin_graphics;
    MirrorCopyFact *recorded = NULL;
    for (MirrorCopyFact *fact = pool->mirror_origin_facts; fact; fact = fact->next) {
        RcRegistryGraphicsStamp stamp = {0};
        const int stage = vk_texture_effect_part_status(fact->part, &stamp);
        uint8_t covered = 0;
        for (uint32_t i = 0; i < fact->count; ++i)
            covered |= mirror_word_mask(begin, fact->spans[i].begin, fact->spans[i].end);
        if (!stage) {
            if (covered) {
                pending = 1;
                recorded = covered == 15 && fact->incarnation == read->incarnation ? fact : NULL;
            }
            continue;
        }
        if (covered) recorded = NULL;
        const int ordered = stage > 0 && stamp.epoch == epoch && stamp.point && stamp.part;
        if (fact->incarnation != read->incarnation || (stage > 0 && (!ordered || stamp.point < last.point))) gap = 1;
        else if (ordered) {
            full |= fact->count == 1 && !fact->spans[0].begin && fact->spans[0].end == pool->import_hi - pool->import_lo;
            last = stamp;
        }
        if (ordered && fact->coherent) {
            if ((int32_t)(fact->submission - pool->mirror_origin_unknown_sub) >= 0) unknown &= (uint8_t)~covered;
        } else unknown |= covered;
    }
    const uint8_t status = gap || unknown ? VK_MIRROR_WORD_GAP :
        dirty || pending || !full || last.epoch != epoch ? VK_MIRROR_WORD_PENDING : VK_MIRROR_WORD_READY;
    const VkMirrorWordTrace trace = mirror_word_probe(pool, read, status, dirty, recorded);
    plat_mutex_unlock(&mirror_origin_lock);
    return trace;
}
