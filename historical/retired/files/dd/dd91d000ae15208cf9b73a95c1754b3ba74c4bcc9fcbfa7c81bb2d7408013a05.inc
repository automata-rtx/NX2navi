static int sampler_set_allowed(int index, int limit) {
    return index + 1 != pool_indirect_spare && (index < limit || (PL.direct_mask & (1u << index)));
}

static int sampler_sets_available(int limit) {
    int available = 0;
    const int count = PL.nsets > limit ? PL.nsets : limit;
    for (int i = 0; i < count; ++i) {
        if (!sampler_set_allowed(i, limit)) continue;
        available += i >= PL.nsets || !PL.sets[i] ||
            !__atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE);
    }
    return available;
}


static int sampler_direct_admit(uint64_t scene, int need, int available) {
    static int mode;
    if (!mode) mode = rt_knob("NAMED_DESCRIPTOR_SPARES", "0") ? 1 : -1;
    if (mode < 0 || !PL.direct_bank_limit) return 0;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (frame < PL.direct_retry) return 0;
    unsigned allocated = 0;
    for (int i = 0; i < PL.nsets; ++i) {
        allocated += PL.sets[i] != VK_NULL_HANDLE;
        if (PL.sets[i] && sampler_set_allowed(i, PL.regular_sets) &&
            __atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE) &&
            PL.set_fence[i] != scene) return 0;
    }
    unsigned extras = (unsigned)__builtin_popcount(PL.direct_mask) + (pool_indirect_spare != 0);
    const unsigned wanted = (unsigned)(need - available);
    if (extras + wanted > NAMED_DIRECT_SPARES || allocated + wanted > PL.direct_bank_limit) return 0;
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = NAMED_DIRECT_HOST_BYTES;
    for (unsigned i = 0; i < wanted; ++i) {
        RcBudgetTicket charge = {0};
        if (resource_core_budget_reserve(RC_BUDGET_BUFFER, 0, &cost, &charge) != RC_ADMISSION_OK) goto refused;
        int index = sampler_overflow_admit(0);
        if (index < 0) {
            resource_core_budget_cancel(&charge);
            goto refused;
        }
        PL.direct_charge[index] = charge;
        const RcAdmissionStatus status = resource_core_budget_materialize(&PL.direct_charge[index], &cost);
        if (!rc_admission_accounted(status)) rt_fatal("vk: named descriptor bank reservation changed");
        PL.direct_mask |= 1u << index;
        if (status != RC_ADMISSION_OK) {
            vkDestroyDescriptorPool(vk_ctx()->device, PL.overflow[index], NULL);
            PL.overflow[index] = VK_NULL_HANDLE;
            PL.sets[index] = VK_NULL_HANDLE;
            sampler_direct_release(index);
            while (PL.nsets > PL.regular_sets && !PL.sets[PL.nsets - 1]) PL.nsets--;
            goto refused;
        }
        PL.direct_idle[index] = frame + NAMED_DIRECT_IDLE;
        PL.direct_admits++;
        rt_log("resource-core direct named bank admitted scene=%llu frame=%llu index=%d optional=%u",
               (unsigned long long)scene, (unsigned long long)frame, index,
               (unsigned)__builtin_popcount(PL.direct_mask) + (pool_indirect_spare != 0));
    }
    return 1;
refused:
    PL.direct_refused++;
    PL.direct_retry = frame + NAMED_DIRECT_RETRY;
    return sampler_sets_available(PL.regular_sets) >= need;
}


