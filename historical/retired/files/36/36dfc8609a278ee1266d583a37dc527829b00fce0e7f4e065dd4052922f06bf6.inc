static void physical_guard_release(RcRegistry *r, Writer *writer) {
    if (!writer->physical_slot) return;
    RcRegistryPhysicalGuard *scope = &r->physical_guards[writer->physical_slot - 1];
    RcRegistryPhysicalWriter proof = scope->proof;
    *scope = (RcRegistryPhysicalGuard){0};
    writer->physical_slot = 0;
    proof.release(proof.owner);
}

// A completed member whose detailed footprint is retired still belongs to the conservative closed prefix.
// This keeps the physical evidence bounded even when changing table generations produce distinct footprints.
static int physical_guard_slot(RcRegistry *r) {
    int oldest = -1;
    for (uint32_t i = 0; i < RC_PHYSICAL_GUARD_LIMIT; ++i) {
        const RcRegistryPhysicalGuard *scope = &r->physical_guards[i];
        if (!scope->proof.owner) return i;
        if (!scope->stamp.epoch || (r->completed_graphics_guard && scope->stamp.epoch != r->completed_graphics_epoch)) continue;
        if (oldest < 0 || scope->stamp.point < r->physical_guards[oldest].stamp.point) oldest = i;
    }
    if (oldest < 0) return oldest;
    const RcRegistryPhysicalGuard scope = r->physical_guards[oldest];
    Writer *writer = &r->writers[scope.writer];
    const uint64_t revision = identity(r);
    if (!revision) return -1;
    invalidate(r, (RcSourceRange){0});
    if (scope.stamp.point > r->completed_graphics_point) r->completed_graphics_point = scope.stamp.point;
    if (r->completed_graphics_guard) {
        Writer *summary = &r->writers[r->completed_graphics_guard];
        summary->id = summary->producer_order = revision;
        summary->visibility_latest = gpu_visibility_latest(summary->visibility_latest, writer->visibility_latest);
        free_writer(r, scope.writer);
    } else {
        writer->id = writer->producer_order = revision;
        physical_guard_release(r, writer);
        r->completed_graphics_guard = scope.writer;
        r->completed_graphics_epoch = scope.stamp.epoch;
    }
    return oldest;
}

RcRegistryResult rc_registry_write_guard_physical(RcRegistry *r, RcRegistryWrite ticket,
    RcRegistryPosition at, RcRegistryPhysicalWriter proof) {
    if (!r || !proof.owner || !proof.disjoint || !proof.release || !rc_registry_position_valid(at) || !(at.ordinal & 1))
        return RC_REGISTRY_INVALID;
    lock_registry(r);
    Writer *writer = writer_of(r, ticket);
    RcRegistryResult result = RC_REGISTRY_STALE;
    if (!r->stats.fail_closed && writer && writer->guard && writer->state == WRITE_PENDING &&
        !writer->physical_slot && writer->opaque_recording.part && writer->opaque_recording.command &&
        !rc_registry_position_compare(writer->position, at) &&
        writer->kind == RC_REGISTRY_UNKNOWN && writer->diagnostic_guard_reason == RC_REGISTRY_GUARD_COMMAND_OPAQUE) {
        result = RC_REGISTRY_CAPACITY;
        const int slot = physical_guard_slot(r);
        if (slot >= 0) {
            r->physical_guards[slot] = (RcRegistryPhysicalGuard){.proof=proof,.writer=ticket.index};
            writer->physical_slot = slot + 1;
            result = RC_REGISTRY_OK;
        }
    }
    unlock_registry(r);
    return result;
}

// A physical footprint can exclude an exact device range. The raw guest guard remains active.
static int physical_guard_disjoint(const RcRegistryPhysicalGuard *scope, RcRegistryImageMemory image) {
    const uint64_t mask = image.granularity - 1;
    if (!image.identity || !image.bytes || !image.granularity || (image.granularity & mask) ||
        image.bytes - 1 > UINT64_MAX - image.offset) return 0;
    const uint64_t begin = image.offset & ~mask, last = (image.offset + image.bytes - 1) | mask;
    if (last == UINT64_MAX) return 0;
    return scope->proof.disjoint(scope->proof.owner, image.identity, begin, last - begin + 1) == 1;
}

static int physical_guard_complete(RcRegistry *r, Writer *writer, uint32_t index, RcRegistryPosition at,
                                  RcRegistryGraphicsStamp stamp, uint64_t revision) {
    if (!writer->physical_slot) return 0;
    RcRegistryPhysicalGuard *scope = &r->physical_guards[writer->physical_slot - 1];
    for (uint32_t i = 0; i < RC_PHYSICAL_GUARD_LIMIT; ++i) {
        RcRegistryPhysicalGuard *closed = &r->physical_guards[i];
        if (closed == scope || closed->stamp.epoch != stamp.epoch || closed->proof.owner != scope->proof.owner ||
            closed->proof.disjoint != scope->proof.disjoint || closed->proof.release != scope->proof.release) continue;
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
