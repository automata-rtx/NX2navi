#include "resource_core_vma.h"

int focused_budget_tone(unsigned w, unsigned h, VkImage *, VmaAllocation *);
int focused_budget_standins(int initialize, uint64_t *, uint64_t *);
int focused_budget_gpa(int initialize, uint64_t *, uint64_t *);
void vk_exec_owned_allocations_shutdown(void);
void vk_gpa_shutdown(void);
void focused_budget_sample_now(void);

static int focused_budget_pressure;
int focused_budget_pressure_is_armed(void) {
    return __atomic_load_n(&focused_budget_pressure, __ATOMIC_ACQUIRE);
}

static int focused_budget_probe(const GfxBackend *b, uint8_t *guest) {
    pool_t report = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x900000,
                     .game_mem = guest + 0x900000, .size = 0x100000};
    CHECK(b->pool_init(&report), "actual completion marker destination");
    uint64_t cpu, gpu, buffers, images;
    CHECK(focused_budget_gpa(1, &cpu, &gpu) == 3 && cpu && gpu, "GPA physically retains three shared native owners and its actual independent CPU allocation");
    CHECK(focused_budget_standins(1, &buffers, &images) == 3 && buffers && images, "zero, sink and real initialized native dummy use the shared ledger");
    const uint64_t live_cpu = cpu, live_gpu = gpu;
    const uint64_t live_buffers = buffers, live_images = images;
    VkImage before, current;
    VmaAllocation first, allocation;
    RcAdmissionVector cost;
    CHECK(focused_budget_tone(96, 64, &before, &first) && before && first &&
          resource_core_vma_allocation_cost(first, &cost) == RC_ADMISSION_OK, "actual first owned output created");
    CHECK(focused_budget_tone(96, 64, &current, &allocation) && current == before && allocation == first,
          "same dimensions reuse the same physical allocation");
    vk_upload_flush(1);
    focused_budget_sample_now();
    RcBudgetSnapshot peak;
    resource_core_budget_snapshot(&peak);
    __atomic_store_n(&focused_budget_pressure, 1, __ATOMIC_RELEASE);
    focused_budget_sample_now();
    CHECK(!focused_budget_tone(128, 96, &current, &allocation) && current == before && allocation == first &&
          resource_core_vma_allocation_cost(first, &cost) == RC_ADMISSION_OK, "actual budget refuses resize and retains usable old native output");
    CHECK(!focused_budget_tone(128, 96, &current, &allocation) && current == before,
          "same blocked demand preserves old output until readiness");
    __atomic_store_n(&focused_budget_pressure, 0, __ATOMIC_RELEASE);
    focused_budget_sample_now();
    CHECK(focused_budget_tone(128, 96, &current, &allocation) && current != before && allocation != first &&
          resource_core_vma_allocation_cost(allocation, &cost) == RC_ADMISSION_OK, "restored measured headroom publishes a real replacement");
    const p_clear_buf fill = {.addr = (uintptr_t)report.mem, .size = 4, .value = 0x12345678};
    _Alignas(8) uint8_t commands[512];
    uint8_t *end = put(commands, OP_BEGIN, NULL, 0);
    end = put(end, OP_CLEAR_BUF, &fill, sizeof fill);
    CHECK(xi_submit(b, commands, end), "actual offscreen queue retirement");
    b->finish();
    vk_device_wait_idle();
    vk_mem_collect();
    CHECK(resource_core_vma_allocation_cost(first, &cost) == RC_ADMISSION_STALE, "actual old output charge retires through completed queue");
    b->pool_fini(&report);
    vk_exec_owned_allocations_shutdown();
    vk_gpa_shutdown();
    CHECK(!focused_budget_gpa(0, &cpu, &gpu) && !cpu && !gpu &&
          !focused_budget_standins(0, &buffers, &images) && !buffers && !images &&
          resource_core_vma_allocation_cost(allocation, &cost) == RC_ADMISSION_STALE,
          "native recorded-use teardown retires real charged owners once");
    printf("focused-budget: gpa_cpu=%llu gpa_gpu=%llu dummy_buffer_bytes=%llu dummy_image_bytes=%llu resize_denied=1 reuse_same=1 resize_recovered=1 destroyed=1\n",
           (unsigned long long)live_cpu, (unsigned long long)live_gpu,
           (unsigned long long)live_buffers, (unsigned long long)live_images);
    return 0;
}

