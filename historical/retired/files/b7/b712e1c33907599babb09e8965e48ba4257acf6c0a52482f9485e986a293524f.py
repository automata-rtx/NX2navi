"""Build the actual shared-budget allocation and pressure-control probe."""
import argparse
from pathlib import Path
import runpy

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
shared = runpy.run_path(str(BUILD / "resource-core-native-fixtures/build_patch_probe.py"))


def augment(out, original, put, one, payloads):
    probe = original("vk_exec_probe.c")
    marker = "int probe_vkexec(void) {"
    probe = one(probe, marker, '#include "focused_budget_probe.inc"\n\n' + marker)
    marker = '    const char *ordered = getenv("NX2NAVI_PROBE_ATTACHMENT_ORDER");'
    probe = one(probe, marker, """    if (getenv("NX2NAVI_PROBE_BUDGET_OWNERS")) {
        const int bad = focused_budget_probe(b, guest);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
""" + marker)
    put("vk_exec_probe.c", probe)
    payloads["runtime/focused_budget_probe.inc"] = (HERE / "probe.inc").read_bytes()

    budget = original("resource_core_budget.c")
    marker = "    platform_sample(&next);"
    budget = one(budget, marker, marker + """
    extern int focused_budget_pressure_is_armed(void);
    if (focused_budget_pressure_is_armed())
        for (unsigned domain = RC_BUDGET_GPU_FIRST; domain < RC_ADMISSION_MAX_DOMAINS; ++domain)
            if (next.known_mask & (1u << domain)) next.free.amount[domain] = 0;
""")
    put("resource_core_budget.c", budget + """
void focused_budget_sample_now(void) {
    budget_lock();
    init_locked();
    sample_locked(2);
    budget_unlock();
}
""")
    tm = original("vk_tonemap.c")
    marker = "    const RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = 0, .dependency = &TM.retry};"
    tm = one(tm, marker, """    extern int focused_budget_pressure_is_armed(void);
    if (focused_budget_pressure_is_armed()) ai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
""" + marker)
    put("vk_tonemap.c", tm + """
int focused_budget_tone(unsigned w, unsigned h, VkImage *image, VmaAllocation *allocation) {
    const int result = w && h && tm_out(w, h);
    *image = TM.out;
    *allocation = TM.out_alloc;
    return result;
}
""")
    put("vk_exec_draw.c", original("vk_exec_draw.c") + """
int focused_budget_standins(int initialize, uint64_t *buffer_bytes, uint64_t *image_bytes) {
    if (initialize) dummies_init();
    *buffer_bytes = *image_bytes = 0;
    const VmaAllocation buffers[] = {Z.zalloc, Z.sink_alloc};
    const VmaAllocation images[] = {Z.img[0].alloc};
    int live = 0;
    for (unsigned i = 0; i < 2; ++i) {
        RcAdmissionVector cost;
        if (resource_core_vma_allocation_cost(buffers[i], &cost) != RC_ADMISSION_OK) continue;
        for (unsigned d = RC_BUDGET_GPU_FIRST; d < RC_ADMISSION_MAX_DOMAINS; ++d) *buffer_bytes += cost.amount[d];
        ++live;
    }
    RcAdmissionVector cost;
    if (resource_core_vma_allocation_cost(images[0], &cost) == RC_ADMISSION_OK) {
        for (unsigned d = RC_BUDGET_GPU_FIRST; d < RC_ADMISSION_MAX_DOMAINS; ++d) *image_bytes += cost.amount[d];
        ++live;
    }
    return live;
}
""")
    gpa = original("vk_gpa.c")
    marker = "    if (resource_core_budget_reserve(RC_BUDGET_BUFFER, 1, &host, &G.host_storage) != RC_ADMISSION_OK) return 0;"
    gpa = one(gpa, marker, """    RcBudgetRefusal host_refusal;
    const RcAdmissionStatus available = resource_core_budget_reserve_report(RC_BUDGET_BUFFER, 1, &host, &G.host_storage, &host_refusal);
    printf("focused-budget-gpa: host_status=%d capacity=%#x unknown=%#x stale=%#x\\n",
           available, host_refusal.capacity_mask, host_refusal.unknown_mask, host_refusal.stale_mask);
    if (available != RC_ADMISSION_OK) return 0;""")
    put("vk_gpa.c", gpa + """
int focused_budget_gpa(int initialize, uint64_t *cpu, uint64_t *gpu) {
    if (initialize) {
        const int before = G.state, wanted = vk_gpa_wanted();
        const VkDescriptorBufferInfo info = vk_gpa_info();
        printf("focused-budget-gpa: wanted=%d state_before=%d state=%d buffer=%p\\n",
               wanted, before, G.state, (void *)info.buffer);
        if (!info.buffer) return 0;
    }
    *cpu = *gpu = 0;
    RcAdmissionVector cost;
    if (resource_core_budget_ticket_cost(&G.host_storage, &cost) == RC_ADMISSION_OK)
        *cpu = cost.amount[RC_BUDGET_RAM];
    const VmaAllocation allocations[] = {G.alloc, G.dummy_alloc, G.scratch_alloc};
    int count = 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (resource_core_vma_allocation_cost(allocations[i], &cost) != RC_ADMISSION_OK) continue;
        for (unsigned d = RC_BUDGET_GPU_FIRST; d < RC_ADMISSION_MAX_DOMAINS; ++d) *gpu += cost.amount[d];
        ++count;
    }
    if (initialize)
        printf("focused-budget-gpa: owners=%d cpu=%llu gpu=%llu\\n", count, (unsigned long long)*cpu, (unsigned long long)*gpu);
    return count;
}
""")
    return {"pressure_control": "derivative-only GPU free telemetry to zero during actual tone resize with dedicated placement"}


EXTRA_UNITS = {"resource_core_budget.c"}

if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("parent", type=Path)
    ap.add_argument("assembly", type=Path)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    shared["build"](args.parent, args.assembly, args.output, Path(__file__))

