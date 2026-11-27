// Placement facts describe actual Vulkan memory. They never establish guest visibility or projection.
int rc_registry_image_memory(RcRegistry *r, RcRegistryImageBinding image, RcRegistryImageMemory memory) {
    if (!r || !image.image || !memory.identity || !memory.bytes || memory.bytes > UINT64_MAX - memory.offset) return 0;
    lock_registry(r);
    Writer *owner = native_attachment_writer(r, image);
    int exact = owner && !r->stats.fail_closed;
    if (exact) {
        if (!owner->image_memory.identity) owner->image_memory = memory;
        else exact = owner->image_memory.identity == memory.identity && owner->image_memory.offset == memory.offset &&
                     owner->image_memory.bytes == memory.bytes;
    }
    unlock_registry(r);
    return exact;
}

int rc_registry_placed_image_version(RcRegistry *r, RcRegistryImageBinding image, uint64_t birth,
                                     RcRegistryPosition read, RcRegistryNativeAttachment *out) {
    if (!r || !out || !image.image || !birth || !rc_registry_position_valid(read)) return 0;
    lock_registry(r);
    const Writer *owner = native_attachment_writer(r, image);
    const RcRegistryNativeAttachment *version = owner ? owner->native_attachment : NULL;
    int exact = !r->stats.fail_closed && owner && owner->image_memory.identity &&
        version && version->version && version->birth == birth && rc_registry_position_compare(version->output, read) < 0;
    if (exact) *out = *version;
    unlock_registry(r);
    return exact;
}

// The adapter attests the actual selected native attachment and its active Vulkan recording. This advances
// that native image only. The optional initialized cut remains a candidate until alias checks pass at use.
int rc_registry_placed_attachment_advance(RcRegistry *r, RcRegistryImageBinding image, uint64_t birth,
    RcRegistryPosition output, RcRegistryNativeRecording recording, RcRegistryPosition initialized) {
    if (!r || !image.image || !birth || !recording.part || !recording.command || !rc_registry_position_valid(output) ||
        rc_registry_position_compare(initialized, output) >= 0) return 0;
    lock_registry(r);
    Writer *owner = native_attachment_writer(r, image);
    RcRegistryNativeAttachment *prior = owner ? owner->native_attachment : NULL;
    int exact = !r->stats.fail_closed && read_position_open(r, output) && owner && owner->image_memory.identity &&
        (!prior || !prior->version || (prior->birth == birth && rc_registry_position_compare(prior->output, output) < 0));
    if (exact && !prior) prior = owner->native_attachment = calloc(1, sizeof *prior);
    uint64_t version = exact && prior ? identity(r) : 0;
    if (version) *prior = (RcRegistryNativeAttachment){birth, version, initialized, output, recording, 0};
    unlock_registry(r);
    return version != 0;
}

static int actual_image_memory_disjoint(const Writer *a, const Writer *b) {
    const RcRegistryImageMemory x = a->image_memory, y = b->image_memory;
    return x.identity && y.identity && (x.identity != y.identity ||
           x.offset + x.bytes <= y.offset || y.offset + y.bytes <= x.offset);
}

typedef struct {
    NativeImageRead logical;
    const Writer *owner;
    RcRegistryPosition established;
} PlacedPhysicalRead;

static int placed_physical_read_blocker(RcRegistry *r, uint32_t i, void *arg) {
    const PlacedPhysicalRead *state = arg;
    const Writer *w = &r->writers[i];
    const NativeImageRead *wanted = &state->logical;
    if (w == state->owner) return 0;
    if (w->state == WRITE_HOLD && actual_image_memory_disjoint(state->owner, w)) return 0;
    if (w->state != WRITE_PENDING || w->kind != RC_REGISTRY_IMAGE || w->guard || w->image_incomplete || !w->image_count)
        return native_image_read_blocker(r, i, (void *)wanted);
    for (uint32_t j = image_position_lower(w, state->established); j < w->image_count; ++j) {
        const ImageProducer *produced = &w->image_positions[j];
        if (rc_registry_position_compare(produced->position, wanted->read) >= 0) break;
        if (produced->unresolved || produced->unknown) return 1;
        if (!produced->active || image_binding_equal(produced->image, wanted->binding)) continue;
        const Writer *actual = native_attachment_writer(r, produced->image);
        if (!actual || !actual_image_memory_disjoint(state->owner, actual)) return 1;
    }
    return 0;
}

int rc_registry_placed_image_read_current(RcRegistry *r, RcRegistryImageBinding image, RcInterval whole,
        RcRegistryPosition output, RcRegistryPosition established, RcRegistryPosition read, int queued_predecessor) {
    if (!r || !image.image || !rc_registry_position_valid(established) || !rc_registry_position_valid(output) ||
        !rc_registry_position_valid(read) || rc_registry_position_compare(established, output) > 0 ||
        rc_registry_position_compare(output, read) >= 0) return 0;
    lock_registry(r);
    Writer *w = writer_of(r, image.hold);
    PlacedPhysicalRead state = {{established, read, image}, w, established};
    // Actual overlapping Vulkan image writes invalidate their peer placements at emission. The registry still
    // blocks unresolved, overlapping raw/GPA work since layout establishment, and unknown image lineage.
    int exact = !r->stats.fail_closed && read_position_open(r, read) &&
        (output.scene == read.scene || queued_predecessor || rc_registry_position_compare(output, r->handed) <= 0) &&
        native_image_hold_exact(r, w, image.hold, image.image, &whole) && w->image_memory.identity &&
        !rc_registry_position_compare(w->native_output, output) &&
        !authority_overlaps(r, whole.range, placed_physical_read_blocker, &state);
    unlock_registry(r);
    return exact;
}
