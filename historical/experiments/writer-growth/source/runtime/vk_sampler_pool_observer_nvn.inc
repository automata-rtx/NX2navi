// Observes the original NVN object boundary. The compatibility backend itself is still slot-global.
enum { OBS_SAMPLER_POOL_KEYS = 64 };
typedef struct {
    const dpool_t *object;
    uint64_t incarnation, registrations;
    uint32_t births, finalized, slots;
    int live;
} SamplerObservedObject;
static struct {
    PlatMutex lock;
    SamplerObservedObject slots[OBS_SAMPLER_POOL_KEYS];
    uint64_t births, registrations, unknown_registrations;
    uint32_t count, pending, overflow;
} sampler_origin_obs = {.lock = PLAT_MUTEX_INIT};

int sampler_pool_observer_on(void) {
    static int enabled;
    int result = __atomic_load_n(&enabled, __ATOMIC_RELAXED);
    if (!result) {
        result = 1 + (rt_knob("SAMPLER_POOL_OBS", "0") == 1);
        __atomic_store_n(&enabled, result, __ATOMIC_RELAXED);
    }
    return result == 2;
}

static SamplerObservedObject *sampler_pool_observer_lookup(const dpool_t *pool) {
    for (uint32_t i = 0; i < sampler_origin_obs.count; ++i)
        if (sampler_origin_obs.slots[i].object == pool) return &sampler_origin_obs.slots[i];
    return NULL;
}

static void sampler_pool_observer_init(const dpool_t *pool) {
    if (!sampler_pool_observer_on() || !pool) return;
    plat_mutex_lock(&sampler_origin_obs.lock);
    SamplerObservedObject *record = sampler_pool_observer_lookup(pool);
    if (!record && sampler_origin_obs.count < OBS_SAMPLER_POOL_KEYS)
        record = &sampler_origin_obs.slots[sampler_origin_obs.count++];
    if (record) {
        *record = (SamplerObservedObject){.object = pool, .incarnation = ++sampler_origin_obs.births,
            .births = record->births + 1, .finalized = record->finalized, .slots = pool->n > 0 ? (uint32_t)pool->n : 0,
            .live = 1};
    } else sampler_origin_obs.overflow = 1;
    plat_mutex_unlock(&sampler_origin_obs.lock);
}

static void sampler_pool_observer_fini(const dpool_t *pool) {
    if (!sampler_pool_observer_on() || !pool) return;
    plat_mutex_lock(&sampler_origin_obs.lock);
    SamplerObservedObject *record = sampler_pool_observer_lookup(pool);
    if (record && record->live) {
        record->live = 0;
        record->finalized++;
    }
    plat_mutex_unlock(&sampler_origin_obs.lock);
}

// The guest call may race a bind. Mark any overlapping call rather than associating it with a Vulkan generation.
static uint64_t sampler_pool_observer_register_begin(const dpool_t *pool, int slot) {
    if (!sampler_pool_observer_on()) return 0;
    plat_mutex_lock(&sampler_origin_obs.lock);
    SamplerObservedObject *record = sampler_pool_observer_lookup(pool);
    const uint64_t id = record && record->live && slot >= 0 && (uint32_t)slot < record->slots ? record->incarnation : 0;
    sampler_origin_obs.pending++;
    plat_mutex_unlock(&sampler_origin_obs.lock);
    return id;
}

static void sampler_pool_observer_register_end(const dpool_t *pool, uint64_t incarnation) {
    if (!sampler_pool_observer_on()) return;
    plat_mutex_lock(&sampler_origin_obs.lock);
    SamplerObservedObject *record = sampler_pool_observer_lookup(pool);
    if (record && record->live && record->incarnation == incarnation) record->registrations++;
    else sampler_origin_obs.unknown_registrations++;
    sampler_origin_obs.registrations++;
    sampler_origin_obs.pending--;
    plat_mutex_unlock(&sampler_origin_obs.lock);
}

SamplerPoolOriginObservation sampler_pool_observer_origin(const dpool_t *pool) {
    plat_mutex_lock(&sampler_origin_obs.lock);
    SamplerPoolOriginObservation out = {.global_registrations = sampler_origin_obs.registrations,
        .unknown_registrations = sampler_origin_obs.unknown_registrations, .pending = sampler_origin_obs.pending,
        .overflow = sampler_origin_obs.overflow};
    SamplerObservedObject *record = sampler_pool_observer_lookup(pool);
    if (record) {
        out.incarnation = record->live ? record->incarnation : 0;
        out.registrations = record->registrations;
        out.births = record->births;
        out.finalized = record->finalized;
        out.declared_slots = record->slots;
    }
    plat_mutex_unlock(&sampler_origin_obs.lock);
    return out;
}
