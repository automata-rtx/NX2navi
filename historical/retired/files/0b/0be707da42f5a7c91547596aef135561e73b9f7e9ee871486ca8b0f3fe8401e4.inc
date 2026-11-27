// Private measurement of a bounded subset of the original prepared compute list.
static void focused_prewarm_sample(unsigned index, const char *operation, uint64_t words, VkPipeline pipeline) {
    double process, used, total;
    plat_commit_info(&process, &used, &total);
    RcBudgetSnapshot sample;
    resource_core_budget_snapshot(&sample);
    const RcBudgetProducerStats *state = &sample.producer[RC_BUDGET_PIPELINE];
    printf("prewarm-memory: index=%u operation=%s words=%llu created=%d process_mib=%.2f "
           "commit_used_mib=%.2f commit_limit_mib=%.2f device_free_bytes=%llu "
           "pending_commit_bytes=%llu opaque_commit_bytes=%llu\n", index, operation,
           (unsigned long long)words, pipeline != VK_NULL_HANDLE, process, used, total,
           (unsigned long long)sample.sample.free.amount[RC_BUDGET_GPU_FIRST],
           (unsigned long long)state->reserved.amount[RC_BUDGET_COMMIT],
           (unsigned long long)state->opaque_debt.amount[RC_BUDGET_COMMIT]);
}

int focused_prewarm_pressure(void) {
    const char *records = getenv("NX2NAVI_PROBE_PREWARM_RECORDS");
    if (!records || !*records) return 1;
    gfx_shader_record_at(records);
    if (!ensure_init()) return 1;
    enum { LIMIT = 8, RETAIN = LIMIT / 2, MAX_WORDS = 32768 };
    GfxWarmEnt *list = NULL;
    size_t total = gfx_shader_warm_list(&list);
    VkPipeline retained[RETAIN] = {0};
    unsigned issued = 0, tried = 0;
    for (size_t i = 0; i < total && issued < LIMIT && tried < LIMIT * 8; ++i) {
        if (list[i].stage != GFX_STAGE_CS || list[i].prio) continue;
        ++tried;
        int owned = 0;
        const GfxShader *shader = gfx_shader_load_private(list[i].iid, &owned);
        if (!shader) continue;
        uint64_t words = 0;
        (void)gfx_shader_spirv(shader, &words);
        if (!words || words > MAX_WORDS) {
            if (owned) gfx_shader_release_private(shader);
            continue;
        }
        focused_prewarm_sample(issued, "before-admission", words, VK_NULL_HANDLE);
        double estimate;
        if (!gate_enter(0, &estimate)) {
            focused_prewarm_sample(issued, "shared-budget-refusal", words, VK_NULL_HANDLE);
            if (owned) gfx_shader_release_private(shader);
            break;
        }
        Bindings bindings = {0};
        const char *reason = NULL;
        plat_mutex_lock(&P.lock);
        const Layout *layout = compute_layout(shader, &bindings, &reason);
        plat_mutex_unlock(&P.lock);
        VkPipeline pipeline = layout ? compute_create(shader, layout, 0) : VK_NULL_HANDLE;
        focused_prewarm_sample(issued, "after-driver-create", words, pipeline);
        gate_leave(estimate);
        focused_prewarm_sample(issued, "after-ledger-settlement", words, pipeline);
        if (owned) gfx_shader_release_private(shader);
        if (!pipeline) continue;
        if (issued < RETAIN) {
            vkDestroyPipeline(P.device, pipeline, NULL);
            resource_core_budget_refresh();
            focused_prewarm_sample(issued, "after-immediate-destroy", words, VK_NULL_HANDLE);
        } else retained[issued - RETAIN] = pipeline;
        ++issued;
    }
    free(list);
    resource_core_budget_refresh();
    focused_prewarm_sample(issued, "before-retained-destroy", 0, VK_NULL_HANDLE);
    for (unsigned i = 0; i < RETAIN; ++i)
        if (retained[i]) vkDestroyPipeline(P.device, retained[i], NULL);
    resource_core_budget_refresh();
    focused_prewarm_sample(issued, "after-retained-destroy", 0, VK_NULL_HANDLE);
    printf("prewarm-memory: inspected=%u issued=%u selected_total=%zu\n", tried, issued, total);
    return issued != LIMIT;
}
