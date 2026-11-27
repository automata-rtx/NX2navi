"""Host tests for pipeline admission, worker publication and cancellation."""

import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PIPELINE = (ROOT / "runtime/vk_pipeline.c").read_text(encoding="utf-8")


def function(name):
    match = re.search(r"^(?:static )?[^\n;{}]*\b" + re.escape(name) + r"\([^;{}]*\)\s*\{", PIPELINE, re.M)
    if not match:
        raise ValueError(name)
    depth = 1
    end = match.end()
    while depth:
        depth += (PIPELINE[end] == "{") - (PIPELINE[end] == "}")
        end += 1
    return PIPELINE[match.start():end]


def section(first, following):
    start = PIPELINE.index(first)
    return PIPELINE[start:PIPELINE.index(following, start + len(first))]


base = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#define RC_BUDGET_TEST
#include "resource_core_budget.h"

#define TEST_MB (1024ull * 1024ull)
#define REQUIRED_MARGIN_MB 256ull
#define ROOM 64ull

enum Wake {
    WAKE_GLOBAL,
    WAKE_UNRELATED_HEAP,
    WAKE_RAM,
    WAKE_COMMIT,
    WAKE_STOP,
    WAKE_LOCAL_STOP,
    WAKE_RECORD,
};
typedef struct { enum Wake wake; uint64_t advance_ns; } WakeStep;
static RcBudgetSample telemetry;
static uint64_t test_clock = 1000000000ull;
static unsigned mutex_depth, budget_depth;
static unsigned wait_count, service_count, driver_calls;
static const WakeStep *wakes;
static volatile int32_t local_stop;
static RcBudgetTicket *record_to_release;
static int device_lost;
static unsigned wake_count;
static int stop_during_service;

void vk_pipeline_stop_preparation(void);
static int vk_device_is_lost(void) { return device_lost; }
static void vk_device_lost_check(VkResult result, const char *operation) {
    assert(operation && *operation);
    if (result == VK_ERROR_DEVICE_LOST) device_lost = 1;
}
static void assert_external(void) { assert(!mutex_depth && !budget_depth); }

uint64_t rc_budget_test_now_ns(void) { return test_clock; }
void rc_budget_test_lock(void) { assert_external(); budget_depth++; }
void rc_budget_test_unlock(void) { assert(budget_depth == 1); budget_depth--; }
void rc_budget_test_sample(RcBudgetSample *out) {
    assert(budget_depth == 1);
    *out = telemetry;
}
uint64_t plat_now_ns(void) { return test_clock; }
void rt_log(const char *text, ...) { (void)text; }
_Noreturn void rt_fatal(const char *text, ...) {
    va_list args;
    va_start(args, text);
    vfprintf(stderr, text, args);
    va_end(args);
    fputc('\n', stderr);
    abort();
}

static uint64_t free_at(uint64_t amount) { return (REQUIRED_MARGIN_MB + amount) * TEST_MB; }
static void change_room(uint64_t ram, uint64_t commit) {
    telemetry.free.amount[RC_BUDGET_RAM] = free_at(ram);
    telemetry.free.amount[RC_BUDGET_COMMIT] = free_at(commit);
}

void rc_budget_test_wait(uint32_t milliseconds) {
    assert_external();
    assert(milliseconds && wait_count < wake_count && !driver_calls);
    WakeStep step = wakes[wait_count++];
    test_clock += step.advance_ns;
    switch (step.wake) {
    case WAKE_GLOBAL:
        resource_core_budget_progress();
        break;
    case WAKE_UNRELATED_HEAP:
        telemetry.free.amount[RC_BUDGET_GPU_FIRST] += 2048 * TEST_MB;
        resource_core_budget_refresh();
        break;
    case WAKE_RAM:
        telemetry.free.amount[RC_BUDGET_RAM] = free_at(ROOM);
        resource_core_budget_refresh();
        break;
    case WAKE_COMMIT:
        telemetry.free.amount[RC_BUDGET_COMMIT] = free_at(ROOM);
        resource_core_budget_refresh();
        break;
    case WAKE_STOP:
        vk_pipeline_stop_preparation();
        break;
    case WAKE_LOCAL_STOP:
        local_stop = 1;
        break;
    case WAKE_RECORD:
        assert(record_to_release && record_to_release->token.ledger);
        assert(resource_core_budget_cancel(record_to_release) == RC_ADMISSION_OK);
        record_to_release = NULL;
        break;
    }
}

static unsigned reclaim_probe(void *context, const RcAdmissionVector *deficit) {
    assert_external();
    assert(!context && (deficit->amount[RC_BUDGET_RAM] || deficit->amount[RC_BUDGET_COMMIT]));
    service_count++;
    if (stop_during_service) {
        change_room(ROOM, ROOM);
        test_clock += 1000000000ull;
        vk_pipeline_stop_preparation();
        return RC_BUDGET_RECLAIM_DESTROYED;
    }
    return RC_BUDGET_RECLAIM_NONE;
}

#include "resource_core_budget.c"

static void reset_ledger(uint64_t ram, uint64_t commit) {
    assert_external();
    resource_core_budget_test_reset();
    telemetry = (RcBudgetSample){.known_mask = (1u << (RC_BUDGET_GPU_FIRST + 1)) - 1};
    telemetry.total.amount[RC_BUDGET_RAM] = 16384 * TEST_MB;
    telemetry.total.amount[RC_BUDGET_COMMIT] = 32768 * TEST_MB;
    telemetry.total.amount[RC_BUDGET_GPU_FIRST] = 8192 * TEST_MB;
    telemetry.free.amount[RC_BUDGET_GPU_FIRST] = 2048 * TEST_MB;
    change_room(ram, commit);
    wait_count = service_count = driver_calls = wake_count = 0;
    stop_during_service = local_stop = device_lost = 0;
    wakes = NULL;
    record_to_release = NULL;
    assert(resource_core_budget_register_reclaimer(RC_BUDGET_BUFFER,
        (1u << RC_BUDGET_RAM) | (1u << RC_BUDGET_COMMIT), reclaim_probe, NULL) == RC_ADMISSION_OK);
    resource_core_budget_refresh();
}

static RcBudgetProducerStats pipeline_stats(void) {
    RcBudgetSnapshot snapshot;
    resource_core_budget_snapshot(&snapshot);
    return snapshot.producer[RC_BUDGET_PIPELINE];
}

static void assert_charge(uint64_t reserved, uint64_t opaque) {
    RcBudgetProducerStats stats = pipeline_stats();
    for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++) {
        int constrained = d == RC_BUDGET_RAM || d == RC_BUDGET_COMMIT;
        assert(stats.reserved.amount[d] == (constrained ? reserved * TEST_MB : 0));
        assert(stats.opaque_debt.amount[d] == (constrained ? opaque * TEST_MB : 0));
        assert(!stats.retained.amount[d] && !stats.pending.amount[d]);
    }
}

static void assert_reservation(const RcBudgetTicket *ticket, uint64_t mb) {
    RcAdmissionVector actual;
    assert(resource_core_budget_ticket_cost(ticket, &actual) == RC_ADMISSION_OK);
    for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; d++)
        assert(actual.amount[d] == ((d == RC_BUDGET_RAM || d == RC_BUDGET_COMMIT) ? mb * TEST_MB : 0));
}
'''

admission = section("// One compiler invocation owns", "static VkResult pipe_create_one(")
optional = "\n".join(function(name) for name in
                     ("gate_enter", "gate_leave", "gate_text", "gate_wait_for"))

test_admission = r'''
static void reset(uint64_t ram, uint64_t commit) {
    assert(!pipe_budget.ticket.token.ledger && !pipe_budget.native_entered);
    pipe_budget_stopping = 0;
    assert(!A.inflight && !A.external && !A.threads && !U.lib_workers);
    A.closed = 0;
    memset(&K, 0, sizeof K);
    reset_ledger(ram, commit);
}

static void check_exact_wait(void) {
    reset(16, 16);
    const WakeStep script[] = {
        {WAKE_GLOBAL, 0},
        {WAKE_GLOBAL, 0},
        {WAKE_UNRELATED_HEAP, 2000000},
        {WAKE_RAM, 2000000},
        {WAKE_COMMIT, 31000000000ull},
    };
    wakes = script;
    wake_count = sizeof script / sizeof script[0];

    assert(pipe_budget_acquire(ROOM, 1, NULL, 0) == PIPE_BUDGET_OWNED);
    assert(wait_count == wake_count && service_count == 1 && !driver_calls);
    RcBudgetProducerStats stats = pipeline_stats();
    assert(stats.admitted == 1 && stats.refused == 1);
    assert_reservation(&pipe_budget.ticket, ROOM);
    assert_charge(ROOM, 0);
    pipe_budget_end(PIPE_BUDGET_OWNED);
    assert_charge(0, 0);
}

static void check_record_availability(void) {
    reset(ROOM, ROOM);
    static RcBudgetTicket other[BUDGET_RECORDS];
    const RcAdmissionVector unrelated = {.amount[RC_BUDGET_STAGING] = 1};
    for (unsigned i = 0; i < BUDGET_RECORDS; i++)
        assert(resource_core_budget_reserve(RC_BUDGET_OTHER, 1, &unrelated, &other[i]) == RC_ADMISSION_OK);

    const WakeStep script[] = {{WAKE_GLOBAL, 0}, {WAKE_UNRELATED_HEAP, 2000000}, {WAKE_RECORD, 0}};
    wakes = script;
    wake_count = sizeof script / sizeof script[0];
    record_to_release = &other[0];
    assert(pipe_budget_acquire(ROOM, 1, NULL, 0) == PIPE_BUDGET_OWNED);
    RcBudgetProducerStats stats = pipeline_stats();
    assert(stats.admitted == 1 && stats.refused == 1 && stats.last_refusal.status == RC_ADMISSION_NO_RECORDS);
    assert(wait_count == wake_count && !service_count && !driver_calls && !record_to_release);
    assert_charge(ROOM, 0);
    pipe_budget_end(PIPE_BUDGET_OWNED);
    for (unsigned i = 1; i < BUDGET_RECORDS; i++)
        assert(resource_core_budget_cancel(&other[i]) == RC_ADMISSION_OK);
    assert_charge(0, 0);
}

static void check_terminal_estimate(void) {
    reset(ROOM, ROOM);
    RcAdmissionStatus reason;
    assert(pipe_budget_try_begin(0, 1, &reason) == PIPE_BUDGET_TERMINAL && reason == RC_ADMISSION_INVALID);
    assert(pipe_budget_acquire(16385, 1, NULL, 0) == PIPE_BUDGET_TERMINAL);
    assert(!wait_count && !service_count && !pipeline_stats().admitted && !driver_calls);
    assert_charge(0, 0);
}

static void check_required_stop(void) {
    reset(16, 16);
    const WakeStep script[] = {{WAKE_GLOBAL, 0}, {WAKE_STOP, 31000000000ull}};
    wakes = script;
    wake_count = sizeof script / sizeof script[0];

    assert(pipe_budget_acquire(ROOM, 1, NULL, 0) == PIPE_BUDGET_STOPPED);
    assert(wait_count == wake_count && !pipe_budget.ticket.token.ledger && !driver_calls);
    assert_charge(0, 0);

    reset(ROOM, ROOM);
    vk_pipeline_stop_preparation();
    RcAdmissionStatus reason;
    assert(pipe_budget_acquire(ROOM, 1, NULL, 0) == PIPE_BUDGET_STOPPED);
    assert(pipe_budget_try_begin(ROOM, 0, &reason) == PIPE_BUDGET_STOPPED);
    assert(!wait_count && !service_count && !pipeline_stats().admitted && !driver_calls);
    assert_charge(0, 0);
}

static void check_stop_during_service(void) {
    reset(16, 16);
    stop_during_service = 1;
    assert(pipe_budget_acquire(ROOM, 1, NULL, 0) == PIPE_BUDGET_STOPPED);
    assert(service_count == 1 && !wait_count && !pipeline_stats().admitted && !driver_calls);
    assert_charge(0, 0);
}

static void check_optional_capacity_and_stop(void) {
    // Enough room inside the protected margin for required 64 MiB, but none
    // above the optional reserve. An optional wait cannot use it or service reclaim.
    reset(ROOM, ROOM);
    const WakeStep deadline[] = {{WAKE_GLOBAL, 31000000000ull}};
    wakes = deadline;
    wake_count = 1;
    double took = 0;
    assert(!gate_wait_for(ROOM, "optional startup", &local_stop, &took));
    assert(took == ROOM && wait_count == 1 && !service_count && !pipeline_stats().admitted);
    assert_charge(0, 0);
    assert(pipe_budget_begin(ROOM) == PIPE_BUDGET_OWNED);
    pipe_budget_end(PIPE_BUDGET_OWNED);

    reset(16, 16);
    const WakeStep canceled[] = {{WAKE_LOCAL_STOP, 0}};
    wakes = canceled;
    wake_count = 1;
    assert(!gate_wait_for(ROOM, "optional repair", &local_stop, &took));
    assert(local_stop && wait_count == 1 && !service_count && !pipeline_stats().admitted);
    assert_charge(0, 0);
}

static void check_nested_and_settlement(void) {
    reset(8192, 8192);
    double took = 0;
    assert(gate_enter(ROOM, &took) && took == ROOM);
    assert_reservation(&pipe_budget.ticket, ROOM);
    assert_charge(ROOM, 0);
    RcBudgetTicket first = pipe_budget.ticket;
    RcAdmissionStatus reason;
    assert(pipe_budget_try_begin(32, 0, &reason) == PIPE_BUDGET_BORROWED && reason == RC_ADMISSION_OK);
    assert(pipe_budget_begin(ROOM) == PIPE_BUDGET_BORROWED);
    pipe_budget_end(PIPE_BUDGET_BORROWED);
    assert(pipe_budget_try_begin(80, 0, &reason) == PIPE_BUDGET_REFUSED && reason == RC_ADMISSION_REFUSED);
    assert(pipe_budget_begin(80) == PIPE_BUDGET_REFUSED);
    assert(!wait_count && !service_count && pipeline_stats().admitted == 1 && !driver_calls);
    assert(first.token.ledger == pipe_budget.ticket.token.ledger &&
           first.token.slot == pipe_budget.ticket.token.slot &&
           first.token.generation == pipe_budget.ticket.token.generation);
    assert_reservation(&first, ROOM);
    assert_charge(ROOM, 0);

    gate_leave(took);
    assert_charge(0, 0);
    assert(!pipe_budget.ticket.token.ledger && !pipe_budget.native_entered);
}
'''

worker_types = r'''
typedef int PlatMutex;
typedef int PlatCond;
typedef struct PlatThread { unsigned joined; } PlatThread;
#define PLAT_COND_INIT 0
typedef struct { unsigned unused; } Layout, GKey;
typedef struct { unsigned tag; } VkPipeState;
typedef struct {
    struct Job *job;
    struct { VkPipeline pipeline; } info;
    VkPipeline fast;
    unsigned building, link_queued;
} Pipe;
static struct {
    PlatMutex lock;
    VkDevice device;
    struct { unsigned swaps; } g;
    struct { unsigned graphics, async_built, failures; } stats;
} P;
static struct {
    unsigned loading, left, failed, built, promoted, gate_ended;
    double until;
} K;
static PlatCond done_cv, work_cv, lib_cv, autosave_wake;

static void plat_mutex_lock(PlatMutex *lock) {
    assert(lock == &P.lock);
    assert_external();
    mutex_depth++;
}
static void plat_mutex_unlock(PlatMutex *lock) { assert(lock == &P.lock && mutex_depth == 1); mutex_depth--; }
static void plat_cond_wait(PlatCond *cond, PlatMutex *lock) { (void)cond; (void)lock; abort(); }
static void plat_cond_broadcast(PlatCond *cond) { assert(cond && mutex_depth == 1); }
static void plat_thread_join(PlatThread *thread) { assert_external(); assert(thread && !thread->joined++); }
'''

worker_owners = (
    section("enum { LIB_VI,", "// pre:") +
    section("typedef struct Job {", "// ---- pipeline keys") +
    section("typedef struct LibWait {", "static void u_library_complete(Lib *library);")
)
worker_close = "\n".join(function(name) for name in
                         ("job_unlink", "job_cancel", "u_push", "u_block", "u_unblock", "u_unwait", "u_library_complete", "u_link_owner", "u_cancel",
                          "workers_close", "workers_drain", "vk_pipeline_stop_preparation"))

test_workers = r'''
static void check_drain_graphics(void) {
    reset(ROOM, ROOM);
    Pipe boot = {.building = 1};
    VkPipeline ready = (VkPipeline)(uintptr_t)21;
    Pipe optimized = {.building = 1, .info.pipeline = ready, .fast = ready};
    Job *first = calloc(1, sizeof *first);
    Job *second = calloc(1, sizeof *second);
    assert(first && second);
    *first = (Job){.next = second, .p = &boot, .low = 1, .prebuild = 1, .worker = -1};
    *second = (Job){.prev = first, .p = &optimized, .low = 1, .worker = -1};
    boot.job = first;
    optimized.job = second;
    A.low = first;
    A.low_tail = second;
    A.inflight = 2;
    K.left = 1;
    K.loading = 1;

    PlatThread graphics_worker = {0}, library_worker = {0};
    A.threads = U.lib_workers = 1;
    A.thread[0] = &graphics_worker;
    U.thread[0] = &library_worker;
    vk_pipeline_stop_preparation();
    assert(A.closed && !A.low && !A.low_tail && !A.inflight && !K.left && !K.loading && !K.failed);
    assert(!boot.job && !boot.building && !boot.info.pipeline);
    assert(!optimized.job && !optimized.building && optimized.info.pipeline == ready && optimized.fast == ready);
    assert(!graphics_worker.joined && !library_worker.joined);
    workers_drain();
    workers_drain();
    assert(graphics_worker.joined == 1 && library_worker.joined == 1);
    assert(!A.threads && !U.lib_workers && !A.inflight && !K.left && !mutex_depth);
}

static void check_library_prerequisites(void) {
    reset(ROOM, ROOM);
    Lib first = {.building = 1}, second = {.building = 1}, already_ready = {0};
    VkPipeline fallback = (VkPipeline)(uintptr_t)52;
    Pipe target = {.building = 1, .link_queued = 1, .info.pipeline = fallback, .fast = fallback};
    Job *owner = calloc(1, sizeof *owner);
    LibJob *link = calloc(1, sizeof *link);
    assert(owner && link);
    *owner = (Job){.p = &target, .worker = JOB_WAIT_LINK};
    *link = (LibJob){.p = &target};
    target.job = owner;
    A.inflight = 1;

    plat_mutex_lock(&P.lock);
    Lib *deps[LIB_COUNT] = {&first, &second, &already_ready, &already_ready};
    u_block(link, deps);
    assert(U.blocked == link && link->remaining == 2 && !U.head);
    first.building = 0;
    u_library_complete(&first);
    assert(U.blocked == link && link->remaining == 1 && !U.head && !first.waiters && second.waiters);
    second.building = 0;
    u_library_complete(&second);
    assert(!U.blocked && !link->remaining && U.head == link && U.tail == link && !second.waiters);
    u_library_complete(&second);
    assert(U.head == link && U.tail == link && !link->next);
    plat_mutex_unlock(&P.lock);

    workers_drain();
    assert(!A.inflight && !target.building && !target.link_queued && !target.job);
    assert(target.info.pipeline == fallback && target.fast == fallback);
}

static void check_drain_libraries(void) {
    reset(ROOM, ROOM);
    Lib required = {.building = 1}, optional = {.building = 1}, available = {0};
    Pipe ready = {.link_queued = 1}, waiting = {.link_queued = 1};
    LibJob *shader = calloc(1, sizeof *shader);
    LibJob *speculative = calloc(1, sizeof *speculative);
    LibJob *link = calloc(1, sizeof *link);
    LibJob *blocked = calloc(1, sizeof *blocked);
    Job *ready_owner = calloc(1, sizeof *ready_owner), *waiting_owner = calloc(1, sizeof *waiting_owner);
    assert(shader && speculative && link && blocked && ready_owner && waiting_owner);
    *ready_owner = (Job){.p = &ready, .worker = JOB_WAIT_LINK};
    *waiting_owner = (Job){.p = &waiting, .prebuild = 1, .worker = JOB_WAIT_LINK};
    ready.building = waiting.building = 1;
    ready.job = ready_owner;
    waiting.job = waiting_owner;
    A.inflight = 2;
    K.left = 1;
    *shader = (LibJob){.b = &required};
    *speculative = (LibJob){.b = &optional, .optional = 1};
    *link = (LibJob){.p = &ready};
    *blocked = (LibJob){.p = &waiting};
    required.job = shader;
    optional.job = speculative;
    plat_mutex_lock(&P.lock);
    u_push(shader);
    u_push(speculative);
    u_push(link);
    Lib *deps[LIB_COUNT] = {&required, &optional, &available, &available};
    u_block(blocked, deps);
    assert(U.blocked == blocked && blocked->remaining == 2 && required.waiters && optional.waiters);
    plat_mutex_unlock(&P.lock);

    workers_drain();
    assert(!required.job && !required.building && !required.waiters);
    assert(!optional.job && !optional.building && !optional.waiters);
    assert(!ready.link_queued && !ready.job && !ready.building);
    assert(!waiting.link_queued && !waiting.job && !waiting.building && !K.left && !A.inflight);
    assert(!U.head && !U.tail && !U.low && !U.low_tail && !U.blocked && !mutex_depth);
    workers_drain();
    assert(A.closed && !mutex_depth);
}
'''

native_create = function("pipe_create_one")
native_stubs = r'''
static VkResult native_result;
static VkPipeline expected_handle;
static int expected_compute;
static VkResult native_compile(int compute, VkDevice device, VkPipelineCache cache, uint32_t count,
                               const void *create, const VkAllocationCallbacks *allocator, VkPipeline *out) {
    assert(!mutex_depth && !budget_depth && !device_lost && !pipe_budget_stopping);
    assert(pipe_budget.native_entered && pipe_budget.ticket.token.ledger);
    assert(device == P.device && count == 1 && compute == expected_compute && create && !allocator);
    assert(cache == VK_NULL_HANDLE);
    driver_calls++;
    *out = native_result == VK_SUCCESS ? expected_handle : VK_NULL_HANDLE;
    return native_result;
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateComputePipelines(
    VkDevice device, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo *create,
    const VkAllocationCallbacks *allocator, VkPipeline *out) {
    return native_compile(1, device, cache, count, create, allocator, out);
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateGraphicsPipelines(
    VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo *create,
    const VkAllocationCallbacks *allocator, VkPipeline *out) {
    return native_compile(0, device, cache, count, create, allocator, out);
}

static void check_native_settlement(void) {
    reset(8192, 8192);
    P.device = (VkDevice)(uintptr_t)333;
    expected_handle = (VkPipeline)(uintptr_t)444;
    VkComputePipelineCreateInfo compute = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo graphics = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};

    assert(pipe_budget_begin(ROOM) == PIPE_BUDGET_OWNED);
    vk_pipeline_stop_preparation();
    VkPipeline out = expected_handle;
    assert(pipe_create_one(2, &compute, &out, VK_NULL_HANDLE) == VK_ERROR_INITIALIZATION_FAILED);
    assert(!out && !driver_calls && !pipe_budget.native_entered);
    pipe_budget_end(PIPE_BUDGET_OWNED);
    assert_charge(0, 0);

    reset(8192, 8192);
    assert(pipe_budget_begin(ROOM) == PIPE_BUDGET_OWNED);
    expected_compute = 1;
    native_result = VK_SUCCESS;
    assert(pipe_create_one(2, &compute, &out, VK_NULL_HANDLE) == VK_SUCCESS && out == expected_handle);
    assert(driver_calls == 1);
    assert_charge(ROOM, 0);
    pipe_budget_end(PIPE_BUDGET_OWNED);
    assert_charge(0, ROOM);
    test_clock += 1000000000ull;
    resource_core_budget_refresh();
    assert_charge(0, 0);

    reset(8192, 8192);
    assert(pipe_budget_begin(ROOM) == PIPE_BUDGET_OWNED);
    expected_compute = 0;
    native_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(pipe_create_one(1, &graphics, &out, VK_NULL_HANDLE) == VK_ERROR_OUT_OF_DEVICE_MEMORY && !out);
    assert(driver_calls == 1 && !device_lost);
    pipe_budget_end(PIPE_BUDGET_OWNED);
    assert_charge(0, ROOM);

    reset(8192, 8192);
    assert(pipe_budget_begin(ROOM) == PIPE_BUDGET_OWNED);
    native_result = VK_ERROR_DEVICE_LOST;
    assert(pipe_create_one(1, &graphics, &out, VK_NULL_HANDLE) == VK_ERROR_DEVICE_LOST && !out);
    assert(driver_calls == 1 && device_lost);
    assert(pipe_create_one(1, &graphics, &out, VK_NULL_HANDLE) == VK_ERROR_INITIALIZATION_FAILED);
    assert(driver_calls == 1);
    pipe_budget_end(PIPE_BUDGET_OWNED);
    assert_charge(0, ROOM);
    assert(pipe_budget_begin(ROOM) == PIPE_BUDGET_STOPPED);
}
'''

warm_stubs = r'''
static int prep_mode;
static unsigned startup_compiler_calls;
enum { PERF_CNT_PIPE_ASYNC };
static void ready_note(Pipe *p, int fast) { assert(p && !fast && mutex_depth == 1); }
static void keys_note(const VkPipeState *s) { (void)s; abort(); }
static void perf_count(int counter) { assert(counter == PERF_CNT_PIPE_ASYNC && mutex_depth == 1); }
static void prebuild_report(void) { assert(mutex_depth == 1 && !K.left && !K.loading); }

static VkPipeline create_graphics_admitted(const VkPipeState *s, const GKey *k, const Layout *layout, uint32_t fs_off) {
    assert_external();
    assert(A.external == 1 && A.inflight == 1 && !A.closed && s->tag == 917 && k && !layout && !fs_off);
    VkGraphicsPipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkPipeline out = VK_NULL_HANDLE;
    startup_compiler_calls++;
    (void)pipe_create_one(1, &ci, &out, VK_NULL_HANDLE);
    return out;
}
VKAPI_ATTR void VKAPI_CALL vkDestroyPipeline(VkDevice device, VkPipeline pipe, const VkAllocationCallbacks *allocator) {
    (void)device; (void)pipe; (void)allocator; abort();
}
'''
warm_owner = "\n".join(function(name) for name in ("create_graphics", "job_build", "now_ms", "warm_builder"))
test_warm = r'''
static void check_optional_startup_required_seed(void) {
    reset(ROOM, ROOM);
    Pipe boot = {.building = 1};
    Job *job = calloc(1, sizeof *job);
    assert(job);
    *job = (Job){.p = &boot, .low = 1, .prebuild = 1, .worker = -1, .s = {.tag = 917}};
    boot.job = job;
    A.low = A.low_tail = job;
    A.inflight = K.left = 1;
    K.gate_ended = 1; // The first optional refusal already logged its budget snapshot.
    prep_mode = 0;
    warm_builder(&boot);
    assert(A.low == job && A.low_tail == job && A.inflight == 1 && !A.external && K.left == 1);
    assert(boot.job == job && boot.building && !boot.info.pipeline && startup_compiler_calls == 0);
    assert(!P.stats.failures && !K.failed && !K.built && !wait_count && !service_count && K.gate_ended == 2);
    assert_charge(0, 0);

    prep_mode = 1; // The explicit seed uses the same queue and owns a required compiler grant.
    expected_compute = 0;
    native_result = VK_SUCCESS;
    warm_builder(&boot);
    assert(boot.info.pipeline == expected_handle && !boot.building && !boot.job);
    assert(!A.low && !A.low_tail && !A.inflight && !A.external && !K.left && K.built == 1);
    assert(startup_compiler_calls == 1 && driver_calls == 1 && P.stats.graphics == 1 && P.stats.async_built == 1);
    assert(!K.failed && !P.stats.failures && !wait_count && !service_count);
    assert_charge(0, ROOM);
    prep_mode = 0;
}
'''

main = r'''
int main(void) {
    check_exact_wait();
    check_record_availability();
    check_terminal_estimate();
    check_required_stop();
    check_nested_and_settlement();
    check_optional_capacity_and_stop();
    check_stop_during_service();
    check_native_settlement();
    check_drain_graphics();
    check_drain_libraries();
    check_library_prerequisites();
    check_optional_startup_required_seed();
    return 0;
}
'''


def run():
    cc = Path(os.environ["CC"]).resolve()
    env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
    with tempfile.TemporaryDirectory(prefix="pipeline-progress-host-") as directory:
        source = Path(directory) / "check.c"
        exe = source.with_suffix(".exe")
        source.write_text("\n".join((base, admission, optional, worker_types, worker_owners, worker_close,
                                      test_admission, native_create, native_stubs, test_workers,
                                      warm_stubs, warm_owner, test_warm, main)), encoding="utf-8")
        subprocess.run([str(cc), "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fsanitize-trap=all", "-I" + str(ROOT / "runtime"),
                        str(source), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True, timeout=20)
    print("Pipeline admission, native settlement, startup and queued shutdown passed")


if __name__ == "__main__":
    run()
