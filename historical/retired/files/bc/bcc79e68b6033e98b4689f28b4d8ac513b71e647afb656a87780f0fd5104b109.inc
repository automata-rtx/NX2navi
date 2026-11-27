static inline void regular_payload_free(void *bytes, RcBudgetTicket *charge) {
    if (charge->token.ledger && resource_core_budget_retire(charge) != RC_ADMISSION_OK)
        rt_fatal("vk: cannot retire original buffer capture storage");
    free(bytes);
    if (charge->token.ledger && resource_core_budget_destroyed(charge) != RC_ADMISSION_OK)
        rt_fatal("vk: cannot release original buffer capture storage");
}
