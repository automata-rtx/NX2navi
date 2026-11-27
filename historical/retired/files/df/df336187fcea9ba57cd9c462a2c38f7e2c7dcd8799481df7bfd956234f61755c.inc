RcRegistryResult rc_registry_retire_registration(RcRegistry *r, uint64_t key, uint64_t object) {
    if (!r || !key || !object) return RC_REGISTRY_INVALID;
    lock_registry(r);
    int found;
    uint32_t slot = key_slot(r, 0, key, (RcSourceRange){0}, &found);
    uint32_t index = found ? r->keys[slot] : 0;
    Record *record = index ? &r->records[index] : NULL;
    RcRegistryResult result = RC_REGISTRY_STALE;
    if (record && record->current && record->object == object) {
        uint64_t end = identity(r);
        result = RC_REGISTRY_EXHAUSTED;
        if (end) {
            record->finalized = 1;
            authority_changed(r);
            invalidate_record(r, index, NULL);
            retire_record(r, index, end);
            result = RC_REGISTRY_OK;
        }
    }
    unlock_registry(r);
    return result;
}
