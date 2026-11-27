static int mixed_uniform_descriptor(VkExec *ex, MixedUniformBinding *binding, uint64_t address,
                                     uint64_t bytes, uint64_t align, VkDescriptorBufferInfo *out,
                                     VkUsnapLease *lease) {
    if (binding && binding->owner == ex->dc->res && binding->fence == ex->fence &&
        binding->lease.addr == address && binding->lease.size == bytes && binding->lease.align == align &&
        vk_usnap_lease_valid(&binding->lease)) {
        *out = binding->descriptor;
        *lease = binding->lease;
        return 1;
    }
    if (!vk_usnap_find_lease(address, bytes, align, out, lease)) {
        if (binding) *binding = (MixedUniformBinding){0};
        return 0;
    }
    if (binding) *binding = (MixedUniformBinding){ex->dc->res, ex->fence, *lease, *out};
    return 1;
}


static int source_permission_at(Tex *e, RcRegistryPosition position, RcRegistryReadObservation *out) {
    RcRegistry *r = rc_registry_runtime();
    RcRegistryReadObservation prior = e->source_read_permission, fresh;
    TextureSourceAuthority identity = {.ordered = prior};
    if (!rc_registry_position_valid(position)) return 0;
    int paired = texture_authority_same(&identity, &e->source_committed_authority);
    if (paired && rc_registry_read_revalidate(r, &prior, submit_epoch, position, &fresh) == RC_REGISTRY_OK) {
        e->source_read_permission.scope = fresh.scope;
        if (out) *out = fresh;
        return 1;
    }
    // Extend the original interval by querying its original position. A proof queried after a producer cannot
    // be backdated to certify consumers before that producer, even when it has since completed or cancelled.
    if (paired && prior.scope == submit_epoch && prior.position.scene == position.scene &&
        rc_registry_position_compare(position, prior.position) >= 0 &&
        rc_registry_read_renew(r, &prior, submit_epoch, prior.position, &fresh) == RC_REGISTRY_OK) {
        RcRegistryReadObservation query;
        if (rc_registry_read_revalidate(r, &fresh, submit_epoch, position, &query) == RC_REGISTRY_OK) {
            e->source_read_permission = fresh;
            if (out) *out = query;
            return 1;
        }
    }
    // A different submit or an earlier worker needs its own permission, not a new copy of identical bytes.
    // This observation still refuses unresolved producers. Callers separately prove CPU memory freshness.
    const TextureSourceAuthority *content = &e->source_committed_authority;
    RcRegistryHandle handle = rc_registry_position_valid(content->ordered.position) ?
        content->ordered.handle : content->legacy.handle;
    if (rc_registry_observe_at(r, handle, submit_epoch, position, &fresh) != RC_REGISTRY_OK) return 0;
    identity = (TextureSourceAuthority){.ordered = fresh};
    if (!texture_authority_same(content, &identity)) return 0;
    e->source_read_permission = fresh;
    if (out) *out = fresh;
    return 1;
}


static int cpu_sample_read_permitted(const VkCpuSampleRead *read, const RcRegistryReadObservation *original) {
    RcRegistryReadObservation current;
    return vk_exec_effects_read_allowed(read->address, read->size) &&
        rc_registry_read_revalidate(rc_registry_runtime(), original, submit_epoch,
            vk_exec_resource_position(), &current) == RC_REGISTRY_OK;
}


static int cpu_sample_resident_observe(Tex *entry, const MaterialSource *provider, const VkCpuSampleRead *read,
                                       TextureSourceObservation *observation) {
    if (!provider || read->exact_block || !entry->material->resident.instance || !entry->pub.image ||
        entry->material->resident.image != entry->pub.image || !entry->uploaded || entry->up_retry ||
        !entry->source_registration.id || entry->source_handle.id != read->source.handle.id ||
        entry->source_handle.index != read->source.handle.index ||
        !entry->source_spans || !entry->source_count || !texture_source_stamp_valid(&entry->source_stamp) ||
        !content_image_eligible(entry)) return 0;
    RcRegistryReadObservation permission;
    if (!source_permission_at(entry, read->position, &permission) ||
        vk_mem_observe_subresources(read->address, read->size, &entry->source_stamp, submit_epoch,
            entry->source_spans, entry->source_count, observation) != TEX_SOURCE_CLEAN ||
        !texture_source_stamp_valid(&observation->stamp) ||
        !cpu_sample_read_permitted(read, &permission)) return 0;
    entry->source_authority = (TextureSourceAuthority){.ordered = permission};
    entry->source_authority_stamp = observation->stamp;
    entry->source_blocked = 0;
    resource_bridge.observed++;
    return 1;
}


