"""Scoped raw-origin diagnostics for the offscreen regular-buffer witness."""

def qualify(source, one):
    marker = "static int regular_raw_capture(VkRegularBufferRead *read, const VkMemSpan *span, void *bytes) {"
    report = r'''static int focused_raw_denial(const char *reason, const VkRegularBufferRead *read) {
    if (getenv("NX2NAVI_PROBE_FOCUSED_REGULAR"))
        printf("focused-regular: raw-denial reason=%s role=%u scene=%llu ordinal=%llu address=%#llx bytes=%llu mapping=%llu prot=%llu auth=%llu topology=%llu\n",
               reason, (unsigned)read->role, (unsigned long long)read->position.scene, (unsigned long long)read->position.ordinal,
               (unsigned long long)read->address, (unsigned long long)read->bytes, (unsigned long long)read->mapping,
               (unsigned long long)read->protection, (unsigned long long)read->authority, (unsigned long long)read->topology);
    return 0;
}
'''
    source = one(source, marker, report + marker)
    return one(source, '''    if (!confined || !read->topology || read->topology != vk_mem_gen() ||
        !vk_regular_raw_origin(read->address, read->bytes, span) ||
        !regular_permissions(read->address, read->bytes, read->position, 1)) return 0;''', '''    if (!confined) return focused_raw_denial("guest-layout", read);
    if (!read->topology || read->topology != vk_mem_gen()) return focused_raw_denial("topology", read);
    if (!vk_regular_raw_origin(read->address, read->bytes, span)) return focused_raw_denial("raw-origin", read);
    if (!regular_permissions(read->address, read->bytes, read->position, 1)) return focused_raw_denial("read-permissions", read);''')


def add_provenance(source, one):
    source = qualify(source, one)
    source = one(source, "        if (!mem_freeze(page) || !mem_frozen_stable(page)) return 0;",
        '''        if (!mem_freeze(page)) return focused_raw_denial("freeze-request", read);
        else if (!mem_frozen_stable(page)) return focused_raw_denial("freeze-unstable", read);''')
    source = one(source, '''    if (!read->mapping || !read->protection || !read->authority ||
        !mem_read_hold(read->address, read->bytes)) return 0;''', '''    if (!read->mapping || !read->protection || !read->authority)
        return focused_raw_denial("empty-original-epoch", read);
    if (!mem_read_hold(read->address, read->bytes)) return focused_raw_denial("lease-unavailable", read);''')
    source = one(source, '''    return valid && mem_mapping_range_unchanged(read->address, read->bytes, read->mapping) &&
        mem_protection_range_unchanged(read->address, read->bytes, read->protection) &&
        read->authority == rc_registry_authority_epoch(registry) && read->topology == vk_mem_gen() &&
        vk_regular_raw_origin(read->address, read->bytes, span) &&
        regular_permissions(read->address, read->bytes, read->position, 1);''', '''    if (!valid) return focused_raw_denial("copy-cut", read);
    if (!mem_mapping_range_unchanged(read->address, read->bytes, read->mapping)) return focused_raw_denial("mapping-changed", read);
    if (!mem_protection_range_unchanged(read->address, read->bytes, read->protection)) return focused_raw_denial("protection-changed", read);
    if (read->authority != rc_registry_authority_epoch(registry)) return focused_raw_denial("authority-changed", read);
    if (read->topology != vk_mem_gen()) return focused_raw_denial("topology-changed", read);
    if (!vk_regular_raw_origin(read->address, read->bytes, span)) return focused_raw_denial("origin-changed", read);
    if (!regular_permissions(read->address, read->bytes, read->position, 1)) return focused_raw_denial("read-permissions-changed", read);
    return 1;''')
    return source
