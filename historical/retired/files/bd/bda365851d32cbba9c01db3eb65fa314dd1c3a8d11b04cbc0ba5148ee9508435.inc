static int regular_capacity_ready(const RcVmaDependency *dependency, int (*spare_ready)(void *), void *context) {
    if (spare_ready && spare_ready(context)) return 1;
    if (!dependency->selected) return 0;
    RcBudgetReadiness now;
    resource_core_budget_readiness(1, &now);
    return resource_core_vma_dependency_ready(dependency, &now);
}

// The caller owns its open recording. Only earlier work actually handed to the queue can unblock this wait.
// Its completion performs retire/cache handback without needing the replay or any source/arena locks here.
int vk_regular_buffer_progress(const RcVmaDependency *dependency, uint64_t original, uint64_t earlier,
                               int (*spare_ready)(void *), void *context) {
    if (vk_device_is_lost()) return 0;
    if (regular_capacity_ready(dependency, spare_ready, context)) return 1;
    if (dependency->selected) {
        RcBudgetProgress progress;
        resource_core_budget_service(1, &dependency->peak, &progress);
        resource_core_budget_refresh();
    }
    if (regular_capacity_ready(dependency, spare_ready, context)) return 1;
    if (!earlier || !original || earlier >= original || earlier > vk_sync_handed_final_fence()) return 0;
    const uint64_t deadline = kern_now_ns() + 2000000000ull;
    while (!vk_device_is_lost() && kern_now_ns() < deadline) {
        vk_sync_fence_wait(earlier, 50000000ull);
        vk_mem_collect();
        resource_core_budget_refresh();
        if (regular_capacity_ready(dependency, spare_ready, context)) return 1;
        if (vk_sync_fence_done() >= earlier) resource_core_budget_wait(5);
    }
    return 0;
}
