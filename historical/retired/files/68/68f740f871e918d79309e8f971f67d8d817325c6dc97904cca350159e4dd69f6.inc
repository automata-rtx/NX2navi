enum { INDIRECT_SEED_VIEW = 1, INDIRECT_SEED_CAPACITY, INDIRECT_SEED_DEFAULTS };
typedef struct {
    uint64_t released, cursor, lineage, frame, pool, sampler, revision, policy;
    uint32_t kind, cell, kinds;
    uint8_t reason;
} IndirectSeedWait;
