#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "resource_core_budget.h"
#include "vk_cache_file.h"

typedef struct { VkDevice device; } VkCtx;

void rt_fatal(const char *format, ...) __attribute__((noreturn));
void rt_fatal(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
    abort();
}
void rt_log(const char *format, ...) { (void)format; }
int rt_knob(const char *name, const char *fallback) { (void)name; (void)fallback; return 0; }

typedef struct { RcBudgetTicket *ticket; uint64_t bytes; unsigned state; } TestCharge;
static TestCharge charges[4];
static uint64_t available, host_live, driver_use, reserved, opaque, refreshes;
static unsigned calls, empty_calls, demolitions, merges, force_error;

static TestCharge *charge(const RcBudgetTicket *ticket) {
    for (unsigned i = 0; i < sizeof charges / sizeof *charges; i++)
        if (charges[i].ticket == ticket) return &charges[i];
    abort();
}

RcAdmissionStatus resource_core_budget_reserve(RcBudgetProducer producer, int required,
                                               const RcAdmissionVector *cost, RcBudgetTicket *ticket) {
    uint64_t bytes = cost->amount[RC_BUDGET_COMMIT];
    assert(producer == RC_BUDGET_PIPELINE && !required && bytes == cost->amount[RC_BUDGET_RAM]);
    assert(!ticket->token.ledger);
    if (reserved + host_live + driver_use + opaque + bytes > available) return RC_ADMISSION_REFUSED;
    for (unsigned i = 0; i < sizeof charges / sizeof *charges; i++) {
        if (charges[i].ticket) continue;
        charges[i] = (TestCharge){ticket, bytes, 1};
        ticket->token.ledger = (void *)&charges[i];
        ticket->producer = producer;
        reserved += bytes;
        return RC_ADMISSION_OK;
    }
    abort();
}

RcAdmissionStatus resource_core_budget_cancel(RcBudgetTicket *ticket) {
    TestCharge *entry = charge(ticket);
    assert(entry->state == 1);
    reserved -= entry->bytes;
    *entry = (TestCharge){0};
    *ticket = (RcBudgetTicket){0};
    return RC_ADMISSION_OK;
}

RcAdmissionStatus resource_core_budget_materialize(RcBudgetTicket *ticket, const RcAdmissionVector *actual) {
    TestCharge *entry = charge(ticket);
    assert(entry->state == 1 && entry->bytes == actual->amount[RC_BUDGET_COMMIT]);
    reserved -= entry->bytes;
    host_live += entry->bytes;
    entry->state = 2;
    return RC_ADMISSION_OK;
}

RcAdmissionStatus resource_core_budget_retire(RcBudgetTicket *ticket) {
    TestCharge *entry = charge(ticket);
    assert(entry->state == 2);
    entry->state = 3;
    return RC_ADMISSION_OK;
}

RcAdmissionStatus resource_core_budget_destroyed(RcBudgetTicket *ticket) {
    TestCharge *entry = charge(ticket);
    assert(entry->state == 3);
    host_live -= entry->bytes;
    *entry = (TestCharge){0};
    *ticket = (RcBudgetTicket){0};
    return RC_ADMISSION_OK;
}

RcAdmissionStatus resource_core_budget_opaque_done(RcBudgetTicket *ticket) {
    opaque += charge(ticket)->bytes;
    return resource_core_budget_cancel(ticket);
}

void resource_core_budget_refresh(void) {
    opaque = 0;
    refreshes++;
}

void resource_core_budget_snapshot(RcBudgetSnapshot *out) {
    *out = (RcBudgetSnapshot){0};
    out->sample.process_commit = host_live + driver_use;
}

enum { FILE_SIZE = 4096, DRIVER_FOOTPRINT = 123456, OPAQUE_FLOOR = 64 << 20 };
static const VkPipelineCache fake_cache = (VkPipelineCache)(uintptr_t)1;

VKAPI_ATTR VkResult VKAPI_CALL vkCreatePipelineCache(VkDevice device, const VkPipelineCacheCreateInfo *ci,
                                                     const VkAllocationCallbacks *allocator, VkPipelineCache *out) {
    (void)device;
    (void)allocator;
    calls++;
    assert(reserved >= OPAQUE_FLOOR);
    if (ci->initialDataSize) {
        assert(ci->initialDataSize == FILE_SIZE && host_live == FILE_SIZE && ci->pInitialData);
        assert(((const uint8_t *)ci->pInitialData)[0] == 0xa5);
        if (force_error) return VK_ERROR_OUT_OF_HOST_MEMORY;
    } else {
        empty_calls++;
        assert(!host_live && !ci->pInitialData);
    }
    *out = fake_cache;
    driver_use += DRIVER_FOOTPRINT;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkGetPipelineCacheData(VkDevice device, VkPipelineCache cache, size_t *size, void *data) {
    (void)device;
    assert(cache == fake_cache && !data);
    *size = FILE_SIZE * 2;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkMergePipelineCaches(VkDevice device, VkPipelineCache target,
                                                     uint32_t count, const VkPipelineCache *source) {
    (void)device;
    assert(target == fake_cache && count == 1 && *source == fake_cache);
    assert(reserved > OPAQUE_FLOOR && !host_live);
    merges++;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyPipelineCache(VkDevice device, VkPipelineCache cache, const VkAllocationCallbacks *allocator) {
    (void)device;
    (void)allocator;
    assert(cache == fake_cache && driver_use == DRIVER_FOOTPRINT);
    driver_use -= DRIVER_FOOTPRINT;
    demolitions++;
}

#include "vk_pipeline_cache_budget.inc"
#include "make_under_test.inc"

static void test_startup(const char *path, uint64_t ceiling, int fail_create, unsigned expected_load,
                         unsigned expected_empty, unsigned expected_defer) {
    available = ceiling;
    force_error = fail_create;
    unsigned previous_calls = calls, previous_empty = empty_calls;
    PipeCacheBlob blob = {0};
    uint64_t length;
    int reason, deferred = 0;
    void *data = cache_file_read_owned(path, 1, 0, &length, &reason,
                                       pipe_cache_blob_allocate, pipe_cache_blob_free, &blob);
    assert(length == FILE_SIZE);
    assert(data ? reason == CACHE_FILE_OK && host_live == FILE_SIZE : reason == CACHE_FILE_NO_MEMORY && blob.refused);
    size_t kept;
    VkCtx context = {0};
    VkPipelineCache cache = cache_make(&context, data, data ? FILE_SIZE : 0, &kept, &blob, &deferred);
    assert(calls - previous_calls == expected_load + expected_empty && empty_calls - previous_empty == expected_empty);
    assert((unsigned)(deferred || blob.refused) == expected_defer);
    assert(!host_live && !reserved && !opaque && !blob.ticket.token.ledger);
    if (cache) {
        assert(kept == FILE_SIZE * 2);
        available = DRIVER_FOOTPRINT;
        assert(pipe_cache_driver_merge(NULL, cache, cache) == VK_NOT_READY);
        available = OPAQUE_FLOOR * UINT64_C(2);
        assert(pipe_cache_driver_merge(NULL, cache, cache) == VK_SUCCESS && !reserved && !opaque);
        pipe_cache_driver_destroy(NULL, cache);
    }
    assert(!driver_use);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    FILE *file = fopen(argv[1], "wb");
    assert(file);
    uint8_t bytes[FILE_SIZE];
    memset(bytes, 0xa5, sizeof bytes);
    assert(fwrite(bytes, 1, sizeof bytes, file) == sizeof bytes && !fclose(file));
    test_startup(argv[1], OPAQUE_FLOOR * UINT64_C(2), 0, 1, 0, 0);
    test_startup(argv[1], 0, 0, 0, 0, 1);
    test_startup(argv[1], OPAQUE_FLOOR, 0, 0, 1, 1);
    test_startup(argv[1], OPAQUE_FLOOR * UINT64_C(2), 1, 1, 1, 1);
    assert(!remove(argv[1]));
    assert(calls == 4 && empty_calls == 2 && merges == 3 && demolitions == 3 && refreshes == 10);
    printf("Pipeline cache admission verified %u native-call stand-ins, %u empty retries, %u merges and %u teardowns\n",
           calls, empty_calls, merges, demolitions);
    return 0;
}
