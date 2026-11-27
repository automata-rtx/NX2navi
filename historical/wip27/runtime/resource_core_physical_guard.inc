static void physical_guard_release(RcRegistry *r, Writer *writer) {
    if (!writer->physical_slot) return;
    RcRegistryPhysicalGuard *scope = &r->physical_guards[writer->physical_slot - 1];
    RcRegistryPhysicalWriter proof = scope->proof;
    *scope = (RcRegistryPhysicalGuard){0};
    writer->physical_slot = 0;
    proof.release(proof.owner);
}

static int physical_spill_insert(RcRegistry *r, RcRegistryPhysicalRange range) {
    if (!range.memory || !range.bytes || range.bytes > UINT64_MAX - range.offset) return 0;
    if (range.external) return 1; // Placed device pool allocations cannot alias external host imports.
    for (uint32_t i = 0; i < r->physical_spill_count;) {
        const RcRegistryPhysicalRange old = r->physical_spill[i];
        const uint64_t end = range.offset + range.bytes, old_end = old.offset + old.bytes;
        if (old.memory != range.memory || old_end < range.offset || end < old.offset) {
            ++i;
            continue;
        }
        if (old.offset < range.offset) range.offset = old.offset;
        range.bytes = (old_end > end ? old_end : end) - range.offset;
        r->physical_spill[i] = r->physical_spill[--r->physical_spill_count];
        i = 0;
    }
    if (r->physical_spill_count == RC_PHYSICAL_SPILL_LIMIT) return 0;
    r->physical_spill[r->physical_spill_count++] = range;
    return 1;
}

static void physical_spill_add(RcRegistry *r, RcRegistryPhysicalWriter proof) {
    if (r->physical_spill_unknown) return;
    if (!proof.count || !proof.range) {
        r->physical_spill_unknown = 1;
        return;
    }
    const uint32_t count = proof.count(proof.owner);
    for (uint32_t i = 0; i < count; ++i) {
        RcRegistryPhysicalRange range;
        if (!proof.range(proof.owner, i, &range) || !physical_spill_insert(r, range)) {
            r->physical_spill_unknown = 1;
            return;
        }
    }
}

// A completed member whose footprint is retired still has unresolved overlap with an optimal image.
// Normal whole clears cannot replace the required layout transition after an incompatible alias write.
static int physical_guard_slot(RcRegistry *r) {
    int oldest = -1;
    for (uint32_t i = 0; i < RC_PHYSICAL_GUARD_LIMIT; ++i) {
        const RcRegistryPhysicalGuard *scope = &r->physical_guards[i];
        if (!scope->proof.owner) return i;
        if (!scope->stamp.epoch) continue;
        if (oldest < 0 || scope->stamp.point < r->physical_guards[oldest].stamp.point) oldest = i;
    }
    if (oldest < 0) return oldest;
    const RcRegistryPhysicalGuard scope = r->physical_guards[oldest];
    Writer *writer = &r->writers[scope.writer];
    const uint64_t revision = identity(r);
    if (!revision) return -1;
    invalidate(r, (RcSourceRange){0});
    physical_spill_add(r, scope.proof);
    if (r->physical_spill_guard) {
        Writer *summary = &r->writers[r->physical_spill_guard];
        summary->id = summary->producer_order = revision;
        summary->visibility_latest = gpu_visibility_latest(summary->visibility_latest, writer->visibility_latest);
        free_writer(r, scope.writer);
    } else {
        writer->id = writer->producer_order = revision;
        physical_guard_release(r, writer);
        r->physical_spill_guard = scope.writer;
    }
    return oldest;
}

RcRegistryResult rc_registry_write_guard_physical(RcRegistry *r, RcRegistryWrite ticket,
    RcRegistryPosition at, RcRegistryNativeRecording recording, RcRegistryPhysicalWriter proof) {
    if (!r || !proof.owner || !proof.disjoint || !proof.release || !recording.part || !recording.command ||
        !rc_registry_position_valid(at) || !(at.ordinal & 1))
        return RC_REGISTRY_INVALID;
    lock_registry(r);
    Writer *writer = writer_of(r, ticket);
    RcRegistryResult result = RC_REGISTRY_STALE;
    if (!r->stats.fail_closed && writer && writer->guard && writer->state == WRITE_PENDING &&
        !writer->physical_slot && !writer->opaque_recording.part &&
        !rc_registry_position_compare(writer->position, at) &&
        writer->kind == RC_REGISTRY_UNKNOWN && writer->diagnostic_guard_reason == RC_REGISTRY_GUARD_COMMAND_OPAQUE) {
        result = RC_REGISTRY_CAPACITY;
        const int slot = physical_guard_slot(r);
        if (slot >= 0) {
            r->physical_guards[slot] = (RcRegistryPhysicalGuard){.proof=proof,.writer=ticket.index};
            writer->physical_slot = slot + 1;
            writer->opaque_recording = recording;
            result = RC_REGISTRY_OK;
        }
    }
    unlock_registry(r);
    return result;
}

// A physical footprint can exclude an exact device range. The raw guest guard remains active.
static int physical_image_padded(RcRegistryImageMemory image, RcRegistryPhysicalRange *out) {
    const uint64_t mask = image.granularity - 1;
    if (!image.identity || !image.bytes || !image.granularity || (image.granularity & mask) ||
        image.bytes - 1 > UINT64_MAX - image.offset) return 0;
    const uint64_t begin = image.offset & ~mask, last = (image.offset + image.bytes - 1) | mask;
    if (last == UINT64_MAX) return 0;
    *out = (RcRegistryPhysicalRange){image.identity,begin,last - begin + 1,0};
    return 1;
}

static int physical_guard_disjoint(const RcRegistryPhysicalGuard *scope, RcRegistryImageMemory image) {
    RcRegistryPhysicalRange padded;
    return physical_image_padded(image, &padded) &&
        scope->proof.disjoint(scope->proof.owner, padded.memory, padded.offset, padded.bytes) == 1;
}

static int physical_spill_disjoint(const RcRegistry *r, RcRegistryImageMemory image) {
    RcRegistryPhysicalRange padded;
    if (r->physical_spill_unknown || !physical_image_padded(image, &padded)) return 0;
    for (uint32_t i = 0; i < r->physical_spill_count; ++i) {
        const RcRegistryPhysicalRange range = r->physical_spill[i];
        if (range.memory == padded.memory && range.offset < padded.offset + padded.bytes &&
            padded.offset < range.offset + range.bytes) return 0;
    }
    return 1;
}

static int physical_guard_complete(RcRegistry *r, Writer *writer, uint32_t index, RcRegistryPosition at,
                                  RcRegistryGraphicsStamp stamp, uint64_t revision) {
    if (!writer->physical_slot) return 0;
    RcRegistryPhysicalGuard *scope = &r->physical_guards[writer->physical_slot - 1];
    for (uint32_t i = 0; i < RC_PHYSICAL_GUARD_LIMIT; ++i) {
        RcRegistryPhysicalGuard *closed = &r->physical_guards[i];
        if (closed == scope || closed->stamp.epoch != stamp.epoch || closed->proof.owner != scope->proof.owner ||
            closed->proof.disjoint != scope->proof.disjoint || closed->proof.release != scope->proof.release ||
            closed->proof.count != scope->proof.count || closed->proof.range != scope->proof.range) continue;
        Writer *old = &r->writers[closed->writer];
        old->id = old->producer_order = revision;
        old->visibility_latest = gpu_visibility_latest(old->visibility_latest, at);
        if (stamp.point > closed->stamp.point) closed->stamp = stamp;
        free_writer(r, index);
        return 1;
    }
    scope->stamp = stamp;
    writer->id = writer->producer_order = revision;
    writer->diagnostic_flags |= RC_REGISTRY_DIAG_COMPLETED;
    writer->unordered = 1;
    writer->visibility_latest = at;
    writer->position = writer->visibility_position = (RcRegistryPosition){0};
    writer->opaque_recording = (RcRegistryNativeRecording){0};
    writer_set_state(r, writer, WRITE_FOREIGN);
    return 1;
}
