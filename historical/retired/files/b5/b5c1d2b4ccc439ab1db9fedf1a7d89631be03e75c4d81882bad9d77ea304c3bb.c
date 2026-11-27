
#include <assert.h>
#include <stddef.h>
typedef struct { int target; } Desc;
typedef struct { unsigned long long addr; Desc d; } TexKey;
typedef struct Tex { TexKey key; struct Tex *next_at; int released, mapped, swizzle; } Tex;
typedef struct { TexKey t; int finalized; } TexSlot;
static int by_key, by_addr, addr_probes, key_probes;
static Tex *incoming_key, *incoming_addr;
static Tex *nvn_hm_get(const int *map, const void *key) {
    (void)key;
    if (map == &by_key) { key_probes++; return incoming_key; }
    assert(map == &by_addr);
    addr_probes++;
    return incoming_addr;
}
static int native_texture_mapping_matches(const Tex *entry, const TexKey *key) {
    return entry->mapped && entry->key.addr == key->addr;
}
static int same_but_swizzle(const TexKey *a, const TexKey *b) { return a == b; }
static int alias_has_gpu_content(const Tex *p) { return p->swizzle; }
static int follow_size_ok(const Tex *p, const TexKey *k) { return p->key.d.target == k->d.target; }
// Choose the current resident representation of the authored slot before looking at cold preparation.
// Logical priority belongs to the slot's format and view. Physical placement belongs to the chosen image.
static Tex *prior_resident_choice(const TexSlot *slot, const TexKey *key, int cpu_slot, Tex **exact) {
    Tex *entry = nvn_hm_get(&by_key, key);
    if (entry && !native_texture_mapping_matches(entry, &slot->t)) entry = NULL;
    *exact = entry;
    if (entry && !entry->released && !slot->finalized) return entry;
    Tex *compatible = NULL;
    for (Tex *p = nvn_hm_get(&by_addr, &key->addr); p; p = p->next_at) {
        if (p->released || p->key.d.target != key->d.target || !native_texture_mapping_matches(p, &slot->t)) continue;
        if (same_but_swizzle(&p->key, key) && (!cpu_slot || !slot->finalized || alias_has_gpu_content(p))) return p;
        if (!compatible && (!cpu_slot || alias_has_gpu_content(p)) && follow_size_ok(p, key)) compatible = p;
    }
    return compatible;
}

// Choose the current resident representation of the authored slot before looking at cold preparation.
// Logical priority belongs to the slot's format and view. Physical placement belongs to the chosen image.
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


static void compare(TexSlot slot, Tex *key, Tex *address, int cpu, Tex *expected, int expected_probe) {
    Tex *prior_exact, *new_exact;
    int presence = -1;
    incoming_key = key;
    incoming_addr = address;
    Tex *prior = nvn_hm_get(&by_addr, &slot.t.addr);
    assert(prior == address);
    prior = prior_resident_choice(&slot, &slot.t, cpu, &prior_exact);
    assert(prior == expected && addr_probes == expected_probe + 1);
    addr_probes = 0;
    assert(slot_resident_choice(&slot, &slot.t, cpu, &new_exact, &presence) == expected);
    assert(prior_exact == new_exact && addr_probes == expected_probe);
    assert(presence == (address != NULL));
    addr_probes = key_probes = 0;
}
int main(void) {
    const TexSlot slot = {.t={123,{2}}};
    TexSlot finalized = slot;
    finalized.finalized = 1;
    Tex exact = {.key={123,{2}},.mapped=1};
    Tex bad = {.key={123,{2}},.mapped=0};
    Tex wrong_kind = {.key={123,{9}},.mapped=1};
    Tex alias = {.key={123,{2}},.mapped=1,.swizzle=1,.next_at=&exact};
    compare(slot, &exact, &alias, 0, &exact, 0);
    compare(slot, &bad, &alias, 1, &alias, 1);
    compare(finalized, &exact, &alias, 1, &alias, 1);
    compare(slot, NULL, &wrong_kind, 0, NULL, 1);
    compare(slot, NULL, NULL, 1, NULL, 1);
    return 0;
}
