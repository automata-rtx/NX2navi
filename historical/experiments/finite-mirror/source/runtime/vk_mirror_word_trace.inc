// Diagnostic state is bounded by the sampler and protected by mirror_origin_lock.
enum { MIRROR_WORD_TRACE_LIMIT = 8192 };
typedef struct {
    uint64_t offset, mapping, backing;
    uint32_t next, previous, waiting, waiting_sub, latest;
    uint8_t superseded;
} MirrorWord;
typedef struct {
    VkMirrorWordTrace trace;
    MirrorCopyFact *fact;
    uint32_t previous, waiting_next, leader, fact_next;
    uint8_t imported, staged, disposition;
} MirrorWordProbe;

static struct {
    uint32_t words, probes;
    MirrorWord word[MIRROR_WORD_TRACE_LIMIT + 1];
    MirrorWordProbe probe[MIRROR_WORD_TRACE_LIMIT + 1];
} mirror_word_trace;

static uint32_t mirror_word_find(PoolRec *pool, const VkRegularDeviceRead *word) {
    unsigned head = __atomic_load_n(&pool->mirror_word_head, __ATOMIC_RELAXED);
    for (uint32_t i = head; i; i = mirror_word_trace.word[i].next) {
        const MirrorWord *p = &mirror_word_trace.word[i];
        if (p->offset == word->descriptor.offset && p->mapping == word->interval.mapping &&
            p->backing == word->interval.range.backing) return i;
    }
    if (mirror_word_trace.words == MIRROR_WORD_TRACE_LIMIT) return 0;
    const uint32_t i = ++mirror_word_trace.words;
    mirror_word_trace.word[i] = (MirrorWord){.offset = word->descriptor.offset, .mapping = word->interval.mapping,
        .backing = word->interval.range.backing, .next = head};
    __atomic_store_n(&pool->mirror_word_head, i, __ATOMIC_RELEASE);
    return i;
}

static uint8_t mirror_word_mask(uint64_t offset, uint64_t begin, uint64_t end) {
    uint8_t mask = 0;
    for (unsigned i = 0; i < 4; ++i)
        if (offset + i >= begin && offset + i < end) mask |= (uint8_t)(1u << i);
    return mask;
}

static uint8_t mirror_word_disposition(const MirrorCopyFact *fact) {
    if (!fact || !fact->part) return VK_MIRROR_WORD_RECORDED;
    RcRegistryGraphicsStamp stamp = {0};
    const int stage = vk_texture_effect_part_status(fact->part, &stamp);
    if (stage < 0) return VK_MIRROR_WORD_DISCARDED;
    if (!stage) return VK_MIRROR_WORD_RECORDED;
    if (!stamp.epoch || !stamp.point || !stamp.part) return VK_MIRROR_WORD_UNJOINED;
    return stage == 2 ? VK_MIRROR_WORD_COMPLETED : VK_MIRROR_WORD_HANDED;
}

static void mirror_word_finish_fact(MirrorCopyFact *fact) {
    const uint8_t fate = fact->part ? mirror_word_disposition(fact) : VK_MIRROR_WORD_UNJOINED;
    for (uint32_t leader = fact->trace_head; leader; leader = mirror_word_trace.probe[leader].fact_next) {
        MirrorWordProbe *probe = &mirror_word_trace.probe[leader];
        probe->fact = NULL;
        probe->disposition = fate;
    }
}

static void mirror_word_join(MirrorWord *word, MirrorCopyFact *fact, uint32_t leader) {
    MirrorWordProbe *probe = &mirror_word_trace.probe[leader];
    probe->fact = fact;
    probe->fact_next = fact->trace_head;
    fact->trace_head = leader;
    word->latest = leader;
    word->superseded = 0;
}

static void mirror_word_copy(PoolRec *pool, MirrorCopyFact *fact, uint64_t begin, uint64_t end, unsigned source) {
    for (uint32_t i = __atomic_load_n(&pool->mirror_word_head, __ATOMIC_RELAXED); i; i = mirror_word_trace.word[i].next) {
        MirrorWord *word = &mirror_word_trace.word[i];
        const uint8_t mask = mirror_word_mask(word->offset, begin, end);
        if (!mask) continue;
        if (word->latest && mirror_word_trace.probe[word->latest].fact != fact) {
            word->latest = 0;
            word->superseded = 1;
        }
        if (word->waiting && word->waiting_sub == fact->submission) {
            if (!word->latest) mirror_word_join(word, fact, word->waiting);
            for (uint32_t probe = word->waiting; probe; probe = mirror_word_trace.probe[probe].waiting_next)
                mirror_word_trace.probe[probe].leader = word->latest;
            word->waiting = 0;
        }
        if (!word->latest) continue;
        MirrorWordProbe *probe = &mirror_word_trace.probe[word->latest];
        probe->imported &= (uint8_t)~mask;
        probe->staged &= (uint8_t)~mask;
        if (source == MIRROR_SOURCE_IMPORT) probe->imported |= mask;
        else if (source == MIRROR_SOURCE_SNAPSHOT) probe->staged |= mask;
    }
}

static void mirror_word_write(PoolRec *pool, uint64_t begin, uint64_t size) {
    if (!__atomic_load_n(&pool->mirror_word_head, __ATOMIC_ACQUIRE)) return;
    const uint64_t end = size > UINT64_MAX - begin ? UINT64_MAX : begin + size;
    plat_mutex_lock(&mirror_origin_lock);
    for (uint32_t i = __atomic_load_n(&pool->mirror_word_head, __ATOMIC_RELAXED); i; i = mirror_word_trace.word[i].next) {
        MirrorWord *word = &mirror_word_trace.word[i];
        if (mirror_word_mask(word->offset, begin, end)) {
            word->latest = 0;
            word->superseded = 1;
        }
    }
    plat_mutex_unlock(&mirror_origin_lock);
}

static VkMirrorWordTrace mirror_word_probe(PoolRec *pool, const VkRegularDeviceRead *read, uint8_t status,
                                           int dirty, MirrorCopyFact *recorded) {
    VkMirrorWordTrace unsupported = {.status = status};
    if (mirror_word_trace.probes == MIRROR_WORD_TRACE_LIMIT) return unsupported;
    const uint32_t id = mirror_word_find(pool, read);
    if (!id) return unsupported;
    const uint32_t ticket = ++mirror_word_trace.probes;
    MirrorWord *word = &mirror_word_trace.word[id];
    MirrorWordProbe *probe = &mirror_word_trace.probe[ticket];
    probe->trace = (VkMirrorWordTrace){.interval_id = id, .ticket = ticket, .status = status};
    probe->previous = word->previous;
    word->previous = ticket;

    if (status == VK_MIRROR_WORD_PENDING && dirty) {
        if (word->waiting_sub != msub) word->waiting = 0;
        probe->waiting_next = word->waiting;
        word->waiting = ticket;
        word->waiting_sub = msub;
        probe->trace.outcome = VK_MIRROR_WORD_AWAITING;
    } else if (status == VK_MIRROR_WORD_PENDING && recorded) {
        // Old facts merge source classes. Only a single-class fact can identify the exact word's copy.
        if (word->latest && mirror_word_trace.probe[word->latest].fact == recorded) probe->leader = word->latest;
        else if (recorded->sources == MIRROR_SOURCE_IMPORT || recorded->sources == MIRROR_SOURCE_SNAPSHOT) {
            mirror_word_join(word, recorded, ticket);
            probe->leader = ticket;
            if (recorded->sources == MIRROR_SOURCE_IMPORT) probe->imported = 15;
            else probe->staged = 15;
        }
    } else if (status == VK_MIRROR_WORD_READY && !pool->twin) {
        probe->leader = word->latest;
        if (!probe->leader && word->superseded) probe->trace.outcome = VK_MIRROR_WORD_SUPERSEDED;
    }
    return probe->trace;
}

static VkMirrorWordTrace mirror_word_result(uint32_t ticket) {
    if (!ticket || ticket > mirror_word_trace.probes) return (VkMirrorWordTrace){0};
    const MirrorWordProbe *probe = &mirror_word_trace.probe[ticket];
    VkMirrorWordTrace trace = probe->trace;
    if (!probe->leader) return trace;
    const MirrorWordProbe *leader = &mirror_word_trace.probe[probe->leader];
    const uint8_t outcome = leader->fact ? mirror_word_disposition(leader->fact) : leader->disposition;
    trace.source = (uint8_t)((leader->imported ? VK_MIRROR_WORD_COPY_IMPORT : 0) |
                            (leader->staged ? VK_MIRROR_WORD_COPY_SNAPSHOT : 0));
    if ((leader->imported | leader->staged) != 15 && outcome != VK_MIRROR_WORD_DISCARDED)
        trace.outcome = VK_MIRROR_WORD_PARTIAL;
    else trace.outcome = outcome;
    if (trace.outcome == VK_MIRROR_WORD_HANDED || trace.outcome == VK_MIRROR_WORD_COMPLETED)
        trace.generation = probe->leader;
    return trace;
}

VkMirrorWordTrace vk_mem_mirror_word_trace_result(uint32_t ticket) {
    if (!ticket) return (VkMirrorWordTrace){0};
    plat_mutex_lock(&mirror_origin_lock);
    VkMirrorWordTrace trace = mirror_word_result(ticket);
    if (trace.generation) {
        const VkMirrorWordTrace prior = mirror_word_result(mirror_word_trace.probe[ticket].previous);
        if (prior.generation)
            trace.stability = prior.generation == trace.generation ? VK_MIRROR_WORD_REPEAT_SAME : VK_MIRROR_WORD_REPEAT_DIFFERENT;
    }
    plat_mutex_unlock(&mirror_origin_lock);
    return trace;
}
