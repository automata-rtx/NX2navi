static Tex *slot_resident_choice(const TexSlot *slot, const TexKey *key, int cpu_slot, Tex **exact,
                                 int *address_present) {
    Tex *entry = nvn_hm_get(&by_key, key);
    if (entry && !native_texture_mapping_matches(entry, &slot->t)) entry = NULL;
    *exact = entry;
    if (entry && !entry->released && !slot->finalized) {
        // Every exact entry is linked to its address before publication in by_key.
        if (address_present) *address_present = 1;
        return entry;
    }
    Tex *compatible = NULL;
    Tex *head = nvn_hm_get(&by_addr, &key->addr);
    if (address_present) *address_present = head != NULL;
    for (Tex *p = head; p; p = p->next_at) {
        if (p->released || p->key.d.target != key->d.target || !native_texture_mapping_matches(p, &slot->t)) continue;
        if (same_but_swizzle(&p->key, key) && (!cpu_slot || !slot->finalized || alias_has_gpu_content(p))) return p;
        if (!compatible && (!cpu_slot || alias_has_gpu_content(p)) && follow_size_ok(p, key)) compatible = p;
    }
    return compatible;
}

