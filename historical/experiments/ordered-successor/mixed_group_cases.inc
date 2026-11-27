
static void differential(int owner) {
    submit_owner = owner;
    const Result baseline = exercise(0), candidate = exercise(1);
    assert(!memcmp(baseline.descriptor, candidate.descriptor, sizeof baseline.descriptor));
    assert(!memcmp(baseline.lease, candidate.lease, sizeof baseline.lease));
    assert(baseline.scans == candidate.scans && baseline.permissions == candidate.permissions &&
           baseline.counts == candidate.counts && baseline.records == candidate.records &&
           baseline.inline_reads == candidate.inline_reads && baseline.live_reads == candidate.live_reads &&
           baseline.holds == candidate.holds);
    assert(baseline.events_n == candidate.events_n && !memcmp(baseline.events, candidate.events, baseline.events_n));
    printf("Mixed UBO differential (%s): %u ordered permissions, %u snapshot effects, %u ordered calls.\n",
           owner ? "owner" : "worker", candidate.permissions, candidate.records, candidate.events_n);
}

static void witnesses(void) {
    VkMixedUniformGroup group = {0};
    uint32_t hint[2] = {0};
    VkDescriptorBufferInfo value;
    VkUsnapLease lease;
    submit_owner = 1;
    U.on = 1;
    U.proofs = 1;
    U.capture++;
    U.proof_serial = 0;
    U.reg[0].dropped = 0;
    const uint64_t hits = U.hits;
    assert(vk_usnap_find_lease_grouped(0x1000, 16, 16, &value, &lease, &hint[0], &group, 0) == 1);
    assert(vk_usnap_find_lease_grouped(0x3000, 16, 16, &value, &lease, &hint[1], &group, 18) == 1);
    assert(group.members == (1 | (1u << 18)));
    assert(vk_usnap_find_lease_grouped(0x1000, 16, 16, &value, &lease, &hint[0], &group, 0) == VK_MIXED_UNIFORM_RETAINED);
    assert(vk_usnap_find_lease_grouped(0x3000, 16, 16, &value, &lease, &hint[1], &group, 18) == VK_MIXED_UNIFORM_RETAINED);
    assert(U.hits == hits + 4);
    assert(value.buffer == U.arena->buf && value.offset == U.reg[2].off && value.range == 16);
    U.proof_serial = 1;
    // A producer is publishing a drop. Each binder resolves using the original per-region semantics.
    assert(vk_usnap_find_lease_grouped(0x3000, 16, 16, &value, &lease, &hint[1], &group, 18) == 1);
    U.reg[0].dropped = epoch + 1;
    U.proof_serial = 2;
    assert(!vk_usnap_find_lease_grouped(0x1000, 16, 16, &value, &lease, &hint[0], &group, 0));
    assert(!group.members);
    assert(vk_usnap_find_lease_grouped(0x3000, 16, 16, &value, &lease, &hint[1], &group, 18) == 1);
    assert(!vk_usnap_find_lease_grouped(0x3001, 16, 16, &value, &lease, &hint[1], &group, 18));
    assert(!vk_usnap_find_lease_grouped(0x3000, 65, 16, &value, &lease, &hint[1], &group, 18));
    assert(vk_usnap_find_lease_grouped(0x3000, 16, 16, &value, &lease, &hint[1], &group, 18) == VK_MIXED_UNIFORM_RETAINED);
    U.capture++;
    U.arena = &arenas[0];
    assert(vk_usnap_find_lease_grouped(0x3000, 16, 16, &value, &lease, &hint[1], &group, 18) == 1);
    assert(value.buffer == arenas[0].buf && lease.capture == U.capture);
    submit_owner = 0;
    assert(vk_usnap_find_lease_grouped(0x3000, 16, 16, &value, &lease, &hint[1], &group, 18) == 1);
}

int main(void) {
    differential(1);
    differential(0);
    witnesses();
    puts("Mixed submit group publications and descriptor lifetime passed");
}
