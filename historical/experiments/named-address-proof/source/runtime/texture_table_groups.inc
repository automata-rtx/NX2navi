// The group owns no texture references. Its members retain the exact installed holds.
// Slot links are one-based so row zero has the same lifecycle as any other row.
enum { TABLE_GROUP_BUCKETS = 8192 };
typedef struct {
    VkTableNativeGroupKey key;
    uint64_t serial, revision;
    uint32_t head, next, prev, count, clean;
} TextureAddressGroup;

typedef struct {
    uint64_t revision;
    uint32_t group, next, prev;
} TextureAddressMember;

typedef struct {
    TextureAddressGroup groups[VK_POOL_TEX + 1];
    TextureAddressMember members[VK_POOL_TEX];
    uint32_t buckets[TABLE_GROUP_BUCKETS], used, free;
} TextureAddressGroups;

static TextureAddressGroups *named_address_groups;
static int named_address_group_option;
static struct { uint64_t accepted, avoided, missed, ns, joins, detaches; } named_address_group_work;

static int named_address_group_enabled(void) {
    if (!named_address_group_option)
        named_address_group_option = rt_knob("TEXTURE_TABLE_ADDRESS_GROUPS", "0") ? 1 : -1;
    return named_address_group_option > 0;
}

static unsigned named_address_bucket(uint64_t address) {
    address = (address ^ (address >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    return (unsigned)((address ^ (address >> 27)) & (TABLE_GROUP_BUCKETS - 1));
}

static VkTableSelection named_table_effective_selection(uint32_t id) {
    VkTableSelection selection = named_table.selection[id];
    if (named_address_groups) {
        const TextureAddressMember *member = &named_address_groups->members[id];
        const TextureAddressGroup *group = &named_address_groups->groups[member->group];
        if (member->group && member->revision != group->revision) selection.serial = group->serial;
    }
    return selection;
}

static void named_table_set_selection_serial(uint32_t id, uint64_t serial) {
    named_table.selection[id].serial = serial;
    if (named_address_groups) {
        TextureAddressMember *member = &named_address_groups->members[id];
        if (member->group) member->revision = named_address_groups->groups[member->group].revision;
    }
}

static void named_address_clean_changed(uintptr_t owner, int change, void *unused) {
    (void)unused;
    TextureAddressMember *member = &named_address_groups->members[owner - 1];
    TextureAddressGroup *group = &named_address_groups->groups[member->group];
    if (!member->group || (change < 0 && !group->clean)) rt_fatal("vk: invalid texture address group membership");
    if (change < 0) --group->clean;
    else ++group->clean;
}

static void named_address_detach(uint32_t id) {
    TextureAddressGroups *index = named_address_groups;
    if (!index || !index->members[id].group) return;
    TextureAddressMember *member = &index->members[id];
    const uint32_t g = member->group;
    TextureAddressGroup *group = &index->groups[g];
    named_table.selection[id] = named_table_effective_selection(id);
    fresh_deps_exclude_start(named_table.watch.ranges, named_table.watch.nodes[id][0], 0);
    if (member->prev) index->members[member->prev - 1].next = member->next;
    else group->head = member->next;
    if (member->next) index->members[member->next - 1].prev = member->prev;
    *member = (TextureAddressMember){0};
    --group->count;
    if (group->count == 1)
        fresh_deps_exclude_start(named_table.watch.ranges, named_table.watch.nodes[group->head - 1][0], 0);
    if (!group->count) {
        if (group->prev) index->groups[group->prev].next = group->next;
        else index->buckets[named_address_bucket(group->key.authored.offset)] = group->next;
        if (group->next) index->groups[group->next].prev = group->prev;
        *group = (TextureAddressGroup){.next = index->free};
        index->free = g;
    }
    if (route_cadence_on) ++named_address_group_work.detaches;
}

static void named_address_forget(void) {
    if (!named_address_groups) return;
    fresh_deps_observe_excluded_starts(named_table.watch.ranges, NULL, NULL);
    free(named_address_groups);
    named_address_groups = NULL;
}

static void named_address_attach(uint32_t id, const VkTextureTableCut *cut, uint32_t kinds) {
    if (!named_address_group_enabled() || !named_table.watch.exact || named_table.retry[id] ||
        named_table.compatibility_window[id] ||
        named_table.selection[id].kind != VK_TABLE_SELECTION_NATIVE || named_table.watch.nodes[id][1] ||
        !named_table.watch.nodes[id][0] || !rc_range_equal(named_table.authored[id], named_table.resolved[id])) return;
    const TextureTableDirectViews views = texture_table_direct_views(id, kinds, PL.image, named_table.holds);
    VkTableNativeGroupKey key;
    if (!vk_texture_table_native_group_key_locked(cut, id, named_table.registrations[id], named_table.selection[id],
            named_table.authored[id], named_table.resolved[id], views.image, views.hold, &key)) return;
    TextureAddressGroups *index = named_address_groups;
    if (!index) {
        if (!(index = calloc(1, sizeof *index))) { named_address_group_option = -1; return; }
        named_address_groups = index;
        fresh_deps_observe_excluded_starts(named_table.watch.ranges, named_address_clean_changed, NULL);
    }
    const uint64_t serial = named_table.selection[id].serial;
    uint32_t *bucket = &index->buckets[named_address_bucket(key.authored.offset)];
    uint32_t g = *bucket;
    while (g && (index->groups[g].serial != serial ||
                 !vk_texture_table_native_group_key_equal(&index->groups[g].key, &key))) g = index->groups[g].next;
    if (!g) {
        if (index->free) { g = index->free; index->free = index->groups[g].next; }
        else if (index->used < VK_POOL_TEX) g = ++index->used;
        else return;
        index->groups[g] = (TextureAddressGroup){.key = key, .serial = serial, .next = *bucket};
        if (*bucket) index->groups[*bucket].prev = g;
        *bucket = g;
    }
    TextureAddressGroup *group = &index->groups[g];
    TextureAddressMember *member = &index->members[id];
    *member = (TextureAddressMember){.revision = group->revision, .group = g, .next = group->head};
    if (group->head) index->members[group->head - 1].prev = id + 1;
    if (group->count == 1)
        fresh_deps_exclude_start(named_table.watch.ranges, named_table.watch.nodes[group->head - 1][0], 1);
    group->head = id + 1;
    if (++group->count > 1) fresh_deps_exclude_start(named_table.watch.ranges, named_table.watch.nodes[id][0], 1);
    if (route_cadence_on) ++named_address_group_work.joins;
}

static int named_table_address_affected(uintptr_t owner, void *batch);

static void named_address_visit(uint64_t address, VkTextureTableAddressBatch *batch) {
    TextureAddressGroups *index = named_address_groups;
    if (!index) return;
    const uint32_t head = index->buckets[named_address_bucket(address)];
    if (!head) return;
    const uint64_t start = route_cadence_on ? kern_now_ns() : 0;
    for (uint32_t g = head; g; g = index->groups[g].next) {
        TextureAddressGroup *group = &index->groups[g];
        // A singleton is still in the exact-start index. The normal address visit handles it.
        if (group->key.authored.offset != address || !group->clean || group->count < 2) continue;
        uint64_t serial;
        const uint32_t representative = group->head - 1;
        if (named_table.watch.group_topology && group->revision != UINT64_MAX &&
            vk_texture_table_native_group_prove_locked(named_table.cut, representative,
                named_table.registrations[representative], &group->key, named_table.watch.group_topology, &serial) &&
            named_table.watch.group_authority == rc_registry_authority_epoch(rc_registry_runtime())) {
            group->serial = serial;
            ++group->revision;
            if (start) {
                ++named_address_group_work.accepted;
                named_address_group_work.avoided += group->clean;
            }
            continue;
        }
        if (start) ++named_address_group_work.missed;
        for (uint32_t row = group->head; row; row = index->members[row - 1].next)
            fresh_deps_mark_start_node_if(named_table.watch.ranges, named_table.watch.nodes[row - 1][0], address,
                                          named_table_address_affected, batch);
    }
    if (start) named_address_group_work.ns += kern_now_ns() - start;
}
