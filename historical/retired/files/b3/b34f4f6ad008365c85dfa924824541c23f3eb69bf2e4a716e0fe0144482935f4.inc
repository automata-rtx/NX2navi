typedef struct TextureNativeCohort TextureNativeCohort;
struct TextureNativeCohort {
    TextureNativeCohort *next, **previous;
    VkTextureTableNativeProof proof;
    VkTextureTableNativeMapping mapping;
    VkTextureTableViewHold *hold;
    uint64_t address, checked;
    uint32_t count;
    uint16_t head; // One-based logical cell.
    uint8_t invalid;
};
enum { TABLE_NATIVE_BUCKETS = 1024 };
typedef struct {
    TextureNativeCohort *cohort;
    uint16_t previous, next;
} TextureNativeMember;
typedef struct {
    TextureNativeCohort *by_address[TABLE_NATIVE_BUCKETS];
    TextureNativeMember member[VK_POOL_TEX];
    const VkTextureTableCut *cut; // Borrowed from the installed projection under its planner/texture locks.
    uint64_t observation;
} TextureNativeCohorts;

// Reverse dependencies belong to the desired named projection. Physical publications retain native views
// independently and never receive dirtiness for a later authored or source cut.
typedef struct {
    FreshDeps *ranges;
    uint32_t nodes[VK_POOL_TEX][2];
    uint64_t mapping, gpu_mapping, protection, bytes, images, content, schedule, byte_serial;
    unsigned observation;
    int capture, exact;
    TextureNativeCohorts *native;
} TextureTableWatch;

enum { TABLE_REGION_SHIFT = VK_TEXTURE_TABLE_REGION_SHIFT,
       TABLE_CPU_REGIONS = RT_ADDRESS_LIMIT >> TABLE_REGION_SHIFT,
       TABLE_REGION_COUNT = (RT_GPU_VA_BASE + RT_GPU_VA_SIZE) >> TABLE_REGION_SHIFT };

static struct { uint64_t checked, retained, rejected, released, window; } native_watch_stats;

static uint32_t texture_native_bucket(uint64_t address) {
    uint64_t hash = (address ^ (address >> 17)) * UINT64_C(0x9e3779b97f4a7c15);
    return (uint32_t)(hash >> (64 - 10));
}

static void texture_native_watch_unlink(TextureTableWatch *watch, uint32_t id) {
    if (!watch->native) return;
    TextureNativeMember *members = watch->native->member;
    TextureNativeMember *member = &members[id];
    TextureNativeCohort *group = member->cohort;
    if (!group) return;
    if (member->previous) members[member->previous - 1].next = member->next;
    else group->head = member->next;
    if (member->next) members[member->next - 1].previous = member->previous;
    *member = (TextureNativeMember){0};
    fresh_deps_watch_start(watch->ranges, watch->nodes[id][0], 1);
    if (--group->count) return;
    *group->previous = group->next;
    if (group->next) group->next->previous = group->previous;
    vk_texture_table_view_hold_release_locked(group->hold);
    free(group);
    native_watch_stats.released++;
}

static void texture_native_watch_set(TextureTableWatch *watch, const VkTextureTableCut *cut, uint32_t id,
                                     uint64_t address, VkImage image, uintptr_t winner, VkTextureTableViewHold *hold) {
    if (!watch->native) return;
    TextureNativeMember *member = &watch->native->member[id];
    TextureNativeCohort *group = member->cohort;
    VkTextureTableNativeMapping mapping;
    if (!winner || !image || !hold || !watch->nodes[id][0] || watch->nodes[id][1] ||
        !vk_texture_table_native_mapping_locked(cut, id, &mapping)) {
        texture_native_watch_unlink(watch, id);
        return;
    }
    // Equal resolver keys can have different authored pool/serial eligibility. At one topology,
    // successful queries of the same exact extent use the same window and run. Failed queries
    // supply no mapping to the resolver. Never share a winner across those classes or topologies.
    if (group && !group->invalid && group->address == address && group->proof.image.image == image &&
        group->proof.winner == winner && group->hold == hold &&
        group->mapping.topology == mapping.topology && group->mapping.mapped == mapping.mapped) {
        fresh_deps_watch_start(watch->ranges, watch->nodes[id][0], 0);
        return;
    }
    texture_native_watch_unlink(watch, id);
    TextureNativeCohort **head = &watch->native->by_address[texture_native_bucket(address)];
    for (group = *head; group; group = group->next)
        if (!group->invalid && group->address == address && group->proof.image.image == image &&
            group->proof.winner == winner && group->hold == hold &&
            group->mapping.topology == mapping.topology && group->mapping.mapped == mapping.mapped) break;
    if (!group) {
        VkTextureTableNativeProof proof;
        if (!vk_texture_table_native_capture_locked(cut, id, image, winner, &proof)) return;
        group = calloc(1, sizeof *group);
        if (!group) return;
        group->proof = proof;
        group->mapping = mapping;
        group->hold = hold;
        group->address = address;
        group->next = *head;
        group->previous = head;
        if (*head) (*head)->previous = &group->next;
        *head = group;
        vk_texture_table_view_hold_retain(hold);
    }
    *member = (TextureNativeMember){.cohort = group, .next = group->head};
    if (group->head) watch->native->member[group->head - 1].previous = (uint16_t)(id + 1);
    group->head = (uint16_t)(id + 1);
    group->count++;
    fresh_deps_watch_start(watch->ranges, watch->nodes[id][0], 0);
}

static void texture_native_watch_address(TextureTableWatch *watch, uint64_t address) {
    TextureNativeCohorts *native = watch->native;
    if (!native) return;
    for (TextureNativeCohort *group = native->by_address[texture_native_bucket(address)]; group; group = group->next) {
        if (group->address != address || group->checked == native->observation) continue;
        group->checked = native->observation;
        native_watch_stats.checked++;
        if (!group->invalid && native->cut && group->mapping.topology == vk_native_effect_topology() &&
            vk_texture_table_native_current_locked(native->cut, group->head - 1, &group->proof, group->hold) &&
            group->mapping.topology == vk_native_effect_topology()) {
            native_watch_stats.retained += group->count;
            continue;
        }
        group->invalid = 1;
        native_watch_stats.rejected += group->count;
        for (uint32_t id = group->head; id; id = native->member[id - 1].next)
            fresh_deps_mark(watch->ranges, watch->nodes[id - 1][0]);
    }
}

static void texture_native_watch_reset(TextureTableWatch *watch) {
    if (!watch->native) return;
    for (uint32_t bucket = 0; bucket < TABLE_NATIVE_BUCKETS; ++bucket) {
        TextureNativeCohort *group = watch->native->by_address[bucket];
        while (group) {
            TextureNativeCohort *next = group->next;
            vk_texture_table_view_hold_release_locked(group->hold);
            free(group);
            group = next;
        }
    }
    free(watch->native);
    watch->native = NULL;
}

