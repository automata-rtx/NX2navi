// Borrow the exact address visitor's texture lock. No receipt survives that visit.
enum { TEXTURE_ADDRESS_CACHE_BITS = 3, TEXTURE_ADDRESS_CACHE_SIZE = 1 << TEXTURE_ADDRESS_CACHE_BITS };
static struct {
    VkTextureTableAddressBatch *batch;
    VkTextureTableAddressBatch prior[TEXTURE_ADDRESS_CACHE_SIZE];
    uint64_t source, topology, authority;
    unsigned used;
} texture_address_cache;

int vk_texture_table_address_cache_begin(VkTextureTableAddressBatch *batch) {
    // The same texture lock serializes option reads and prevents overlapping visits.
    static int enabled = -1;
    if (enabled < 0) enabled = rt_knob("TEXTURE_TABLE_NATIVE_VISIT_CACHE", "0") != 0;
    if (!enabled || texture_address_cache.batch) return 0;
    texture_address_cache.batch = batch;
    texture_address_cache.used = 0;
    texture_address_cache.source = vk_texture_table_source_serial_locked();
    texture_address_cache.topology = vk_native_effect_topology();
    texture_address_cache.authority = rc_registry_authority_epoch(rc_registry_runtime());
    return 1;
}

void vk_texture_table_address_cache_end(VkTextureTableAddressBatch *batch) {
    if (texture_address_cache.batch == batch) texture_address_cache.batch = NULL;
}

static unsigned texture_address_cache_slot(VkImage image, const void *owner) {
    uint64_t key = ((uintptr_t)image >> 4) ^ ((uintptr_t)owner >> 4);
    key ^= key >> 11;
    return (unsigned)((key * UINT64_C(0x9e3779b97f4a7c15)) >> (64 - TEXTURE_ADDRESS_CACHE_BITS));
}

static int texture_address_cache_current(void) {
    if (!texture_address_cache.authority) return 0;
    if (texture_address_cache.topology && texture_address_cache.source && texture_address_cache.source != UINT64_MAX &&
        texture_address_cache.source == vk_texture_table_source_serial_locked() &&
        texture_address_cache.topology == vk_native_effect_topology() &&
        texture_address_cache.authority == rc_registry_authority_epoch(rc_registry_runtime())) return 1;
    texture_address_cache.authority = 0;
    texture_address_cache.used = 0;
    return 0;
}

static void texture_address_cache_store(const VkTextureTableAddressBatch *batch) {
    const unsigned slot = texture_address_cache_slot(batch->image, batch->owner);
    texture_address_cache.prior[slot] = *batch;
    texture_address_cache.used |= 1u << slot;
}

static void texture_address_cache_remember(const VkTextureTableAddressBatch *batch) {
    if (texture_address_cache_current()) texture_address_cache_store(batch);
}

static int texture_address_cache_find(VkTextureTableAddressBatch *batch, const ImageTableRegistration *selected,
        VkTableSelection selection, RcSourceRange resolved, VkImage image,
        const VkTextureTableViewHold *held, uint64_t *refreshed_serial) {
    if (!texture_address_cache.used || selection.kind != VK_TABLE_SELECTION_NATIVE || !held || !held->native ||
        held->material || !image || !held->key[1]) return 0;
    const unsigned slot = texture_address_cache_slot(image, held->native);
    if (!(texture_address_cache.used & (1u << slot))) return 0;
    const VkTextureTableAddressBatch *prior = &texture_address_cache.prior[slot];
    if (prior->owner != held->native || prior->image != image || prior->generation != held->key[1] ||
        !texture_address_cache_current()) return 0;
    const Tex *entry = prior->resident;
    if (entry != selection.resident || entry->pub.image != image || entry->released || entry->retiring ||
        entry->superseded || entry->overwritten || entry->up_retry || entry->pub.gone ||
        entry->material || from_storage(entry) ||
        !rc_range_equal(resolved, (RcSourceRange){1, entry->pub.addr, entry->t.L.size}) ||
        !named_table_same_native_choice(prior, &selected->descriptor, selected->finalized != 0) ||
        !vk_native_image_hold_current(held->native, image, held->key[1]) || content_use_image_find(image)) return 0;
    uint64_t serial = 0;
    if (!named_table_refresh_native_serial(entry, selection, resolved, 0, &serial, NULL) ||
        (serial && !refreshed_serial) || !texture_address_cache_current()) return 0;

    // A colliding old winner may replace this bucket. Copy the accepted proof before saving it.
    VkTextureTableAddressBatch hit = *prior;
    if (batch->descriptor) texture_address_cache_store(batch);
    hit.descriptor = &selected->descriptor;
    hit.refresh_serial = serial;
    hit.shared = batch->shared;
    *batch = hit;
    if (refreshed_serial) *refreshed_serial = serial;
    return 1;
}
