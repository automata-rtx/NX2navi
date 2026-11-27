#include <limits.h>

struct VkGpaNativeFootprint {
    RcBudgetTicket charge;
    uint64_t generation;
    uint32_t refs, count, capacity, effect_count;
    int external;
    VkGpaNativeRange ranges[];
};

// The finite input ranges follow the native vector in the same charged allocation.
static VkGpaEffectRange *gpa_footprint_inputs(VkGpaNativeFootprint *p) {
    return (VkGpaEffectRange *)(p->ranges + p->capacity);
}

void vk_gpa_footprint_retain(const VkGpaNativeFootprint *p) {
    if (!p) return;
    const uint32_t old = __atomic_fetch_add(&((VkGpaNativeFootprint *)p)->refs, 1, __ATOMIC_RELAXED);
    if (!old || old == UINT32_MAX) rt_fatal("vk_gpa: retained footprint reference exhausted");
}

void vk_gpa_footprint_release(const VkGpaNativeFootprint *p) {
    if (!p) return;
    VkGpaNativeFootprint *owned = (VkGpaNativeFootprint *)p;
    const uint32_t old = __atomic_fetch_sub(&owned->refs, 1, __ATOMIC_ACQ_REL);
    if (!old) rt_fatal("vk_gpa: returned an unheld footprint");
    if (old != 1) return;
    if (resource_core_budget_retire(&owned->charge) != RC_ADMISSION_OK ||
        resource_core_budget_destroyed(&owned->charge) != RC_ADMISSION_OK)
        rt_fatal("vk_gpa: invalid native footprint budget retirement");
    free(owned);
}

const VkGpaNativeFootprint *vk_gpa_write_footprint(const VkGpaWriteScope *scope) {
    return scope && scope->immutable_topology ? scope->footprint : NULL;
}

uint32_t vk_gpa_footprint_count(const VkGpaNativeFootprint *p) {
    return p ? p->count : 0;
}

int vk_gpa_footprint_range(const VkGpaNativeFootprint *proof, uint32_t index, VkGpaNativeRange *range) {
    if (!proof || !range || index >= proof->count) return 0;
    *range = proof->ranges[index];
    return 1;
}

VkGpaFootprintRelation vk_gpa_footprint_query(const VkGpaNativeFootprint *proof, VkDeviceMemory memory,
                                             uint64_t offset, uint64_t bytes, int independent_device_allocation) {
    if (!proof || !memory || !bytes || offset > UINT64_MAX - bytes) return VK_GPA_FOOTPRINT_UNPROVED;
    uint32_t start = 0, end = proof->count;
    const uintptr_t key = (uintptr_t)memory;
    while (start < end) {
        const uint32_t half = start + (end - start) / 2;
        if ((uintptr_t)proof->ranges[half].memory < key) start = half + 1;
        else end = half;
    }
    for (uint32_t i = start; i < proof->count && proof->ranges[i].memory == memory; ++i) {
        const VkGpaNativeRange *r = &proof->ranges[i];
        if (r->offset >= offset + bytes) break;
        if (r->offset + r->size > offset) return VK_GPA_FOOTPRINT_OVERLAP;
    }
    if (proof->external && !independent_device_allocation) return VK_GPA_FOOTPRINT_UNPROVED;
    return VK_GPA_FOOTPRINT_DISJOINT;
}

static int gpa_range_compare(const void *left, const void *right) {
    const VkGpaNativeRange *a = left, *b = right;
    if (a->memory != b->memory) return (uintptr_t)a->memory < (uintptr_t)b->memory ? -1 : 1;
    if (a->offset != b->offset) return a->offset < b->offset ? -1 : 1;
    return (a->external > b->external) - (a->external < b->external);
}

static int gpa_range(VkGpaNativeRange *storage, uint32_t *count, const VkGpaSourceOwner *source,
                      uint64_t view_base, uint64_t begin, uint64_t end) {
    if (!source->owner || !source->memory || begin < view_base || *count == UINT32_MAX) return 0;
    const uint64_t relative = begin - view_base, bytes = end - begin;
    if (relative > source->size || bytes > source->size - relative ||
        source->offset > UINT64_MAX - relative || bytes > UINT64_MAX - source->offset - relative)
        return 0;
    if (storage) storage[*count] = (VkGpaNativeRange){source->memory, source->offset + relative, bytes, source->external};
    ++*count;
    return 1;
}

// Two passes over only the finite authored bytes. Skip absent L1 blocks and combine adjacent pages
// that resolve to the same installed primary/twin record before reserving storage.
static int gpa_footprint_scan(const VkGpaWriteScope *scope, VkGpaNativeRange *storage, uint32_t *count) {
    *count = 0;
    for (uint32_t i = 0; i < scope->effect_count; ++i) {
        uint64_t begin = scope->effects[i].addr;
        const uint64_t end = begin + scope->effects[i].size;
        if ((end - 1) >> 24 >= L1_N) return 0;
        while (begin < end) {
            const uint32_t word = page_word(begin >> PAGE_SHIFT, 0);
            const uint32_t record = word ? G.cpu[word] : 0;
            const uint64_t granularity = word ? UINT64_C(4096) : UINT64_C(1) << 24;
            uint64_t stop = (begin & ~(granularity - 1)) + granularity;
            if (stop > end) stop = end;
            if (!record) {
                begin = stop;
                continue;
            }
            while (stop < end) {
                const uint32_t next = page_word(stop >> PAGE_SHIFT, 0);
                if (!next || G.cpu[next] != record) break;
                stop += end - stop < 4096 ? end - stop : 4096;
            }
            const typeof(G.authority[0]) *source = &G.authority[record];
            if (begin < source->lo || stop > source->hi ||
                !gpa_range(storage, count, &source->source, source->buffer_base, begin, stop) ||
                (source->twin.owner && !gpa_range(storage, count, &source->twin, source->twin_base, begin, stop)))
                return 0;
            begin = stop;
        }
    }
    return 1;
}

static VkGpaNativeFootprint *footprint_allocate(uint32_t capacity, uint64_t inputs) {
    const uint64_t header = sizeof(VkGpaNativeFootprint) + (uint64_t)capacity * sizeof(VkGpaNativeRange);
    if (header > SIZE_MAX || inputs > SIZE_MAX - header) return NULL;
    const uint64_t bytes = header + inputs;
    const RcAdmissionVector budget = {.amount = {[RC_BUDGET_RAM] = bytes, [RC_BUDGET_COMMIT] = bytes}};
    RcBudgetTicket charge = {0};
    if (resource_core_budget_reserve(RC_BUDGET_BUFFER, 0, &budget, &charge) != RC_ADMISSION_OK) return NULL;
    VkGpaNativeFootprint *proof = malloc((size_t)bytes);
    if (!proof) {
        resource_core_budget_cancel(&charge);
        return NULL;
    }
    if (resource_core_budget_materialize(&charge, &budget) != RC_ADMISSION_OK)
        rt_fatal("vk_gpa: immutable footprint lost its budget reservation");
    *proof = (VkGpaNativeFootprint){.refs = 1, .charge = charge, .capacity = capacity};
    return proof;
}

const VkGpaNativeFootprint *vk_gpa_footprint_from_buffer(VkGpaNativeRange range) {
    if (!range.memory || !range.size || range.size > UINT64_MAX - range.offset) return NULL;
    VkGpaNativeFootprint *proof = footprint_allocate(1, 0);
    if (!proof) return NULL;
    proof->count = 1;
    proof->external = !!range.external;
    proof->ranges[0] = range;
    return proof;
}

static void gpa_footprint_normalize(VkGpaNativeFootprint *proof, uint32_t capacity) {
    qsort(proof->ranges, capacity, sizeof *proof->ranges, gpa_range_compare);
    for (uint32_t i = 0; i < capacity; ++i) {
        const VkGpaNativeRange r = proof->ranges[i];
        VkGpaNativeRange *last = proof->count ? &proof->ranges[proof->count - 1] : NULL;
        if (last && last->memory == r.memory && last->offset + last->size >= r.offset &&
            last->external == r.external) {
            const uint64_t size = r.offset + r.size - last->offset;
            if (size > last->size) last->size = size;
        } else proof->ranges[proof->count++] = r;
        proof->external |= r.external;
    }
}

const VkGpaNativeFootprint *vk_gpa_footprint_union(const VkGpaNativeFootprint *base,
        const VkGpaNativeRange *extra, uint32_t count) {
    const uint32_t prior = base ? base->count : 0;
    if ((!prior && !count) || count > UINT32_MAX - prior || (count && !extra)) return NULL;
    for (uint32_t i = 0; i < count; ++i) {
        const VkGpaNativeRange range = extra[i];
        if (!range.memory || !range.size || range.size > UINT64_MAX - range.offset) return NULL;
    }
    VkGpaNativeFootprint *proof = footprint_allocate(prior + count, 0);
    if (!proof) return NULL;
    if (prior) memcpy(proof->ranges, base->ranges, (size_t)prior * sizeof *proof->ranges);
    if (count) memcpy(proof->ranges + prior, extra, (size_t)count * sizeof *proof->ranges);
    gpa_footprint_normalize(proof, prior + count);
    return proof;
}

static VkGpaNativeFootprint *gpa_footprint_build(const VkGpaWriteScope *scope) {
    uint32_t capacity;
    if (!gpa_footprint_scan(scope, NULL, &capacity)) return NULL;
    const uint64_t inputs = (uint64_t)scope->effect_count * sizeof *scope->effects;
    VkGpaNativeFootprint *proof = footprint_allocate(capacity, inputs);
    if (!proof) return NULL;
    proof->generation = G.topology;
    proof->effect_count = scope->effect_count;
    uint32_t scanned;
    if (!gpa_footprint_scan(scope, proof->ranges, &scanned) || scanned != capacity)
        rt_fatal("vk_gpa: immutable footprint changed while table locked");
    memcpy(gpa_footprint_inputs(proof), scope->effects, (size_t)inputs);
    gpa_footprint_normalize(proof, capacity);
    return proof;
}

