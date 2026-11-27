// The production budget implementation is included above by the existing host harness.
typedef struct {
    RcBudgetTicket ticket;
    RcAdmissionVector charge;
    int idle;
} ReclaimOwner;

static ReclaimOwner owners[4];
static unsigned visited, destroyed, waitful;
static int return_physical;

static unsigned active_reclaimer(void *context, const RcAdmissionVector *deficit) {
    (void)context;
    (void)deficit;
    waitful++;
    return RC_BUDGET_RECLAIM_PENDING;
}

static unsigned idle_reclaimer(void *context, const RcAdmissionVector *deficit) {
    (void)context;
    assert(lock_depth == 0);
    visited++;
    RcAdmissionVector remaining = *deficit;
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof owners / sizeof *owners; ++i) {
        ReclaimOwner *owner = &owners[i];
        if (!owner->idle || !resource_core_budget_reclaim_use(&remaining, &owner->charge)) continue;
        OK(resource_core_budget_retire(&owner->ticket));
        OK(resource_core_budget_destroyed(&owner->ticket));
        owner->idle = 0;
        if (return_physical)
            for (uint32_t domain = 0; domain < RC_ADMISSION_MAX_DOMAINS; ++domain)
                observed.free.amount[domain] += owner->charge.amount[domain];
        ++n;
    }
    destroyed += n;
    return n ? RC_BUDGET_RECLAIM_DESTROYED : RC_BUDGET_RECLAIM_NONE;
}

static void make_owner(unsigned index, RcAdmissionVector charge, int idle) {
    ReclaimOwner *owner = &owners[index];
    owner->charge = charge;
    owner->idle = idle;
    OK(resource_core_budget_reserve(RC_BUDGET_BUFFER, 1, &charge, &owner->ticket));
    OK(resource_core_budget_materialize(&owner->ticket, &charge));
    for (uint32_t domain = 0; domain < RC_ADMISSION_MAX_DOMAINS; ++domain)
        observed.free.amount[domain] -= charge.amount[domain];
    fresh();
}

static void reclaim_start(void) {
    start(100);
    memset(owners, 0, sizeof owners);
    visited = destroyed = waitful = 0;
    return_physical = 1;
    const uint32_t domains = (1u << RC_BUDGET_COMMIT) | (1u << RC_BUDGET_RAM) | (1u << RC_BUDGET_GPU_FIRST);
    OK(resource_core_budget_register_reclaimer(RC_BUDGET_PIPELINE, domains, active_reclaimer, NULL));
    OK(resource_core_budget_register_idle_reclaimer(RC_BUDGET_BUFFER, domains, idle_reclaimer, NULL));
}

static void immediate_required_reclaim(void) {
    RcBudgetProgress progress;
    RcBudgetTicket output = {0};
    reclaim_start();
    make_owner(0, cost(35, 0, 0), 0);
    make_owner(1, cost(50, 0, 0), 1);
    make_owner(2, cost(0, 60, 0), 1);
    RcAdmissionVector host = cost(40, 0, 0);
    IS(resource_core_budget_reserve(RC_BUDGET_TEXTURE, 1, &host, &output), RC_ADMISSION_REFUSED);
    unsigned sampled = sample_count;
    resource_core_budget_service_idle(&host, &progress);
    assert(progress.reclaim == RC_BUDGET_RECLAIM_DESTROYED && !progress.blocked_mask && sample_count > sampled);
    assert(visited == 1 && destroyed == 1 && waitful == 0);
    assert(owners[0].ticket.token.ledger && !owners[1].ticket.token.ledger && owners[2].ticket.token.ledger);
    OK(resource_core_budget_reserve(RC_BUDGET_TEXTURE, 1, &host, &output));
    OK(resource_core_budget_cancel(&output));

    RcAdmissionVector gpu = cost(0, 80, 0);
    resource_core_budget_service_idle(&gpu, &progress);
    assert(progress.reclaim == RC_BUDGET_RECLAIM_DESTROYED && !progress.blocked_mask && destroyed == 2);
    assert(owners[0].ticket.token.ledger && !owners[2].ticket.token.ledger);

    reclaim_start();
    make_owner(0, cost(80, 0, 0), 0);
    resource_core_budget_service_idle(&host, &progress);
    assert(progress.reclaim == RC_BUDGET_RECLAIM_NONE && progress.blocked_mask && destroyed == 0 && !waitful);
    IS(resource_core_budget_reserve(RC_BUDGET_TEXTURE, 1, &host, &output), RC_ADMISSION_REFUSED);
    resource_core_budget_service(1, &host, &progress);
    assert(progress.reclaim == RC_BUDGET_RECLAIM_PENDING && progress.blocked_mask && waitful == 1);

    reclaim_start();
    make_owner(0, cost(80, 0, 0), 1);
    return_physical = 0;
    resource_core_budget_service_idle(&host, &progress);
    assert(progress.reclaim == RC_BUDGET_RECLAIM_DESTROYED && progress.blocked_mask && destroyed == 1);
    IS(resource_core_budget_reserve(RC_BUDGET_TEXTURE, 1, &host, &output), RC_ADMISSION_REFUSED);
    puts("required image reclaim: host/heap selection, held/no-wait, real destruction without sample credit passed");
}
