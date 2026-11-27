"""Exercise the actual parked recorder and native progress dispatcher without Vulkan."""
import os
from pathlib import Path
import subprocess
import tempfile

from pass_end_lock_check import function

ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "runtime/vk_sync.c").read_text()
WALKER = (ROOT / "runtime/vk_exec.c").read_text()
names = (
    "vk_sync_try_provider_idle", "vk_sync_end_provider_idle", "submit_lock",
    "recorder_park", "recorder_resume", "progress_stopped", "progress_marker", "vk_sync_progress_split",
    "progress_capacity_ready", "vk_sync_progress_wait_capacity", "vk_sync_handed_fence",
    "vk_sync_progress_wait_prior", "vk_sync_progress_prepare_pipeline", "wait_executed_signal",
)
split = function(SOURCE, "split_part")
assert "esig.semaphore = progress_tl" in split and "esig.value = progress" in split
assert "queue_submit(c, &si, 0, cur_fence, uses)" in split

prefix = r'''
#include <windows.h>
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "resource_core_budget.h"
typedef SRWLOCK PlatMutex;
typedef CONDITION_VARIABLE PlatCond;
typedef uint64_t VkCommandBuffer;
typedef uint64_t VkSemaphore;
typedef int VkResult;
typedef struct { uint64_t device; } VkCtx;
typedef struct {
    int sType;
    unsigned semaphoreCount;
    VkSemaphore *pSemaphores;
    uint64_t *pValues;
} VkSemaphoreWaitInfo;
typedef struct VkExec {
    int live, recorded, rt_resolved;
    uint64_t fence, dirty;
    VkCommandBuffer cb;
} VkExec;
typedef struct { int sType; VkSemaphore semaphore; uint64_t value, stageMask; } VkSemaphoreSubmitInfo;
typedef struct {
    int sType;
    unsigned commandBufferInfoCount, signalSemaphoreInfoCount;
    VkSemaphoreSubmitInfo *pSignalSemaphoreInfos;
} VkSubmitInfo2;
typedef struct RcVmaDependency { RcAdmissionVector peak; int selected; } RcVmaDependency;
typedef enum {
    VK_SYNC_PROGRESS_UNAVAILABLE, VK_SYNC_PROGRESS_COMPLETE,
    VK_SYNC_PROGRESS_STOPPED, VK_SYNC_PROGRESS_STOPPED_AFTER_CUT
} VkSyncProgressResult;
enum { VK_SUCCESS, VK_TIMEOUT, VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, VK_NULL_HANDLE = 0 };
enum { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO = 5, VK_STRUCTURE_TYPE_SUBMIT_INFO_2, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
static PlatMutex sub_lock = SRWLOCK_INIT;
static PlatCond recorder_resumed = CONDITION_VARIABLE_INIT;
static int recorder_parked;
static _Thread_local uint64_t recording_scene;
static uint64_t issued = 8, done = 5, queued_v = 6, progress_next;
static uint64_t ordinary_parts, covered_ordinary_parts, handed_scene_v;
static int npart_cbs;
static VkSemaphore progress_tl = 2, exec_tl = 3;
static unsigned splits, markers, prefix_finishes, registration_finishes, waits, services, probes, older_waits;
static unsigned executed_waits;
static unsigned pipeline_flushes, pipeline_prepares;
static uint64_t elapsed_ns;
static int stopped, lost, stop_during_wait, lose_on_poll, reusable_after_wait, capacity_after_wait;
static int lose_on_pipeline_flush;
static VkExec *x_cur;
static int rw_chunk, part_start, split_draws, split_at, split_n;
static uint64_t part_t0;
static int recording_failed, fail_drain, fail_pass_end;
static unsigned drains, pass_ends, tail_adoptions;
enum { PW_SPLIT = 11, VK_EXEC_DIRTY_ALL = 15 };
static uint64_t expected_value;
static VkCtx context = {1};
static void plat_mutex_lock(PlatMutex *mutex) { AcquireSRWLockExclusive(mutex); }
static int plat_mutex_trylock(PlatMutex *mutex) { return TryAcquireSRWLockExclusive(mutex); }
static void plat_mutex_unlock(PlatMutex *mutex) { ReleaseSRWLockExclusive(mutex); }
static void plat_cond_wait(PlatCond *cond, PlatMutex *mutex) {
    assert(SleepConditionVariableSRW(cond, mutex, INFINITE, 0));
}
static void plat_cond_broadcast(PlatCond *cond) { WakeAllConditionVariable(cond); }
static int vk_sync_stopping(void) { return stopped; }
static int vk_device_is_lost(void) { return lost; }
static int vk_exec_recording_failed(void) { return recording_failed; }
static uint64_t vk_sync_fence_done(void) { return done; }
static void group_drain(VkExec *ex, int why) {
    assert(ex == x_cur && why == PW_SPLIT && recording_scene == ex->fence && !recorder_parked);
    drains++;
    recording_failed = fail_drain;
}
static void vk_exec_pass_end(VkExec *ex) {
    assert(ex == x_cur && ex->recorded > part_start && !recorder_parked);
    pass_ends++;
    ex->recorded++;
    recording_failed = fail_pass_end;
}
static void vk_exec_draw_new_cb(void) { tail_adoptions++; }
static void vk_device_lost_poll(void) { lost = lose_on_poll; }
static void vk_device_lost_check(VkResult rc, const char *reason) { (void)rc; (void)reason; abort(); }
static void rt_fatal(const char *reason, ...) { (void)reason; abort(); }
static VkCtx *vk_ctx(void) { return &context; }
static uint64_t kern_now_ns(void) { return elapsed_ns; }
static void hold_release(uint64_t value, int aged, int try_only) {
    assert(value == 9 && !aged && !try_only && recorder_parked && !recording_scene);
    assert(plat_mutex_trylock(&sub_lock));
    plat_mutex_unlock(&sub_lock);
    pipeline_flushes++;
    if (lose_on_pipeline_flush) lost = 1;
}
static VkCommandBuffer split_part(int exec, uint64_t progress) {
    assert(recording_scene == 9 && !recorder_parked && !exec && progress);
    expected_value = progress;
    return 20 + ++splits;
}
static VkResult vkWaitSemaphores(uint64_t device, VkSemaphoreWaitInfo *wait, uint64_t ns) {
    if (wait->pSemaphores == &exec_tl) {
        assert(device == 1 && ns <= UINT64_C(100000000) && wait->semaphoreCount == 1);
        executed_waits++;
        elapsed_ns += ns;
        if (*wait->pValues > issued) { if (stop_during_wait) stopped = 1; return VK_TIMEOUT; }
        return VK_SUCCESS;
    }
    assert(device == 1 && ns && recorder_parked && !recording_scene && issued == 8 && queued_v == 6 && done == 5);
    assert(wait->semaphoreCount == 1 && wait->pSemaphores == &progress_tl && *wait->pValues == expected_value);
    if (stop_during_wait) { stopped = 1; return VK_TIMEOUT; }
    return VK_SUCCESS;
}
static void queue_submit(VkCtx *c, const VkSubmitInfo2 *submit, uint64_t value, uint64_t scene, void *uses) {
    assert(c == &context && recording_scene == 9 && !recorder_parked && !value && !scene && !uses);
    assert(!submit->commandBufferInfoCount && submit->signalSemaphoreInfoCount == 1);
    assert(submit->pSignalSemaphoreInfos->semaphore == progress_tl);
    assert(submit->pSignalSemaphoreInfos->stageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    expected_value = submit->pSignalSemaphoreInfos->value;
    markers++;
}
static void vk_exec_draw_update_prefix_completed(VkExec *ex, uint64_t scene) {
    assert(ex->live && scene == 9 && recorder_parked && !recording_scene && !lost && !stopped);
    prefix_finishes++;
}
static void vk_exec_pool_registration_prefix_complete(uint64_t scene) {
    assert(scene == 9 && recorder_parked && prefix_finishes == registration_finishes + 1);
    registration_finishes++;
}
static int fence_wait_impl(uint64_t fence, uint64_t ns) {
    assert(fence == 6 && ns && recorder_parked && !recording_scene);
    older_waits++;
    if (stop_during_wait) { stopped = 1; return 0; }
    return 1;
}
void resource_core_budget_readiness(int required, RcBudgetReadiness *out) {
    assert(required && recorder_parked && !recording_scene);
    *out = (RcBudgetReadiness){.available={{waits && capacity_after_wait ? 12 : 1}}};
}
static int resource_core_vma_dependency_ready(const RcVmaDependency *dependency, const RcBudgetReadiness *now) {
    assert(dependency->selected && dependency->peak.amount[0] == 12);
    return now->available.amount[0] >= dependency->peak.amount[0];
}
void resource_core_budget_service(int required, const RcAdmissionVector *peak, RcBudgetProgress *out) {
    assert(required && recorder_parked && !recording_scene && peak);
    assert(plat_mutex_trylock(&sub_lock)); // the service really runs outside the recorder mutex
    plat_mutex_unlock(&sub_lock);
    assert(peak->amount[0] == 12 || !peak->amount[0]);
    *out = (RcBudgetProgress){.event=++services};
}
void resource_core_budget_wait_since(uint64_t event, uint32_t ms) {
    assert(event == services && ms && recorder_parked);
    waits++;
    if (stop_during_wait) stopped = 1;
}
static int spare_ready(void *context) {
    assert(context == &reusable_after_wait && recorder_parked && !recording_scene);
    probes++;
    return waits && reusable_after_wait;
}
'''

cases = r'''
static HANDLE entrant_started, entrant_entered;
static DWORD WINAPI entrant(void *unused) {
    (void)unused;
    assert(SetEvent(entrant_started));
    submit_lock();
    assert(!recorder_parked && !recording_scene);
    assert(SetEvent(entrant_entered));
    plat_mutex_unlock(&sub_lock);
    return 0;
}
static int prepare_pipeline(void *context) {
    assert(recorder_parked && !recording_scene && issued == 8 && queued_v == 6 && done == 5);
    assert(!vk_sync_try_provider_idle());
    assert(plat_mutex_trylock(&sub_lock));
    plat_mutex_unlock(&sub_lock);
    pipeline_prepares++;
    if (context) {
        HANDLE *other = context;
        *other = CreateThread(NULL, 0, entrant, NULL, 0, NULL);
        assert(*other && WaitForSingleObject(entrant_started, 1000) == WAIT_OBJECT_0);
        assert(WaitForSingleObject(entrant_entered, 10) == WAIT_TIMEOUT);
        return 1;
    }
    stopped = 1;
    return 0;
}
int main(void) {
    assert(vk_sync_handed_fence() == 6);
    assert(vk_sync_progress_wait_prior(6) == VK_SYNC_PROGRESS_UNAVAILABLE);
    assert(vk_sync_progress_prepare_pipeline(prepare_pipeline, NULL) == VK_SYNC_PROGRESS_UNAVAILABLE);
    plat_mutex_lock(&sub_lock);
    recording_scene = 9;
    assert(vk_sync_progress_wait_prior(9) == VK_SYNC_PROGRESS_UNAVAILABLE);
    assert(vk_sync_progress_wait_prior(8) == VK_SYNC_PROGRESS_UNAVAILABLE);
    assert(!older_waits && vk_sync_progress_wait_prior(6) == VK_SYNC_PROGRESS_COMPLETE && older_waits == 1);
    stop_during_wait = 1;
    assert(vk_sync_progress_wait_prior(6) == VK_SYNC_PROGRESS_STOPPED && older_waits == 2);
    stopped = stop_during_wait = 0;

    VkExec ex = {.live=1};
    VkCommandBuffer cb;
    progress_tl = 0;
    assert(vk_sync_progress_split(&ex, &cb, 0) == VK_SYNC_PROGRESS_UNAVAILABLE && !cb && !splits);
    progress_tl = 2;
    assert(vk_sync_progress_split(&ex, &cb, 0) == VK_SYNC_PROGRESS_COMPLETE && cb == 21);
    assert(prefix_finishes == 1 && registration_finishes == 1 && issued == 8 && done == 5 && queued_v == 6);
    stop_during_wait = 1;
    assert(vk_sync_progress_split(&ex, &cb, 0) == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT && cb == 22);
    assert(prefix_finishes == 1 && registration_finishes == 1);
    assert(vk_sync_progress_split(&ex, &cb, 0) == VK_SYNC_PROGRESS_STOPPED && !cb);
    stopped = stop_during_wait = 0;
    lose_on_poll = 1;
    assert(vk_sync_progress_split(&ex, &cb, 0) == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT && cb == 23);
    assert(lost && prefix_finishes == 1 && registration_finishes == 1);
    lost = lose_on_poll = 0;
    ordinary_parts = 1;
    handed_scene_v = 8;
    assert(vk_sync_progress_split(&ex, &cb, 1) == VK_SYNC_PROGRESS_UNAVAILABLE && !cb && !markers);
    handed_scene_v = 9;
    npart_cbs = 1;
    assert(vk_sync_progress_split(&ex, &cb, 1) == VK_SYNC_PROGRESS_UNAVAILABLE && !cb && !markers);
    npart_cbs = 0;
    assert(vk_sync_progress_split(&ex, &cb, 1) == VK_SYNC_PROGRESS_COMPLETE && !cb && markers == 1);
    assert(splits == 3 && prefix_finishes == 2 && registration_finishes == 2 && covered_ordinary_parts == 1);
    assert(vk_sync_progress_split(&ex, &cb, 1) == VK_SYNC_PROGRESS_UNAVAILABLE && !cb && markers == 1);
    ordinary_parts++;
    stop_during_wait = 1;
    assert(vk_sync_progress_split(&ex, &cb, 1) == VK_SYNC_PROGRESS_STOPPED && !cb && markers == 2);
    assert(covered_ordinary_parts == 1 && prefix_finishes == 2 && registration_finishes == 2);
    stopped = stop_during_wait = 0;

    RcVmaDependency dependency = {.peak={{12}}, .selected=1};
    assert(vk_sync_progress_wait_capacity(NULL, NULL, NULL) == VK_SYNC_PROGRESS_UNAVAILABLE);
    capacity_after_wait = 1;
    assert(vk_sync_progress_wait_capacity(&dependency, NULL, NULL) == VK_SYNC_PROGRESS_COMPLETE);
    assert(waits == 1 && services == 1);
    capacity_after_wait = 0;
    reusable_after_wait = 1;
    waits = services = 0;
    assert(vk_sync_progress_wait_capacity(&dependency, spare_ready, &reusable_after_wait) == VK_SYNC_PROGRESS_COMPLETE);
    assert(waits == 1 && services == 1 && probes >= 3);
    stop_during_wait = 1;
    assert(vk_sync_progress_wait_capacity(&dependency, NULL, NULL) == VK_SYNC_PROGRESS_STOPPED);
    assert(recording_scene == 9 && !recorder_parked && waits == 2 && services == 2);

    assert(vk_sync_progress_prepare_pipeline(prepare_pipeline, NULL) == VK_SYNC_PROGRESS_STOPPED);
    assert(!pipeline_flushes && !pipeline_prepares);
    stopped = 0;
    assert(vk_sync_progress_prepare_pipeline(NULL, NULL) == VK_SYNC_PROGRESS_UNAVAILABLE);
    lose_on_pipeline_flush = 1;
    assert(vk_sync_progress_prepare_pipeline(prepare_pipeline, NULL) == VK_SYNC_PROGRESS_STOPPED);
    assert(recording_scene == 9 && !recorder_parked && lost && pipeline_flushes == 1 && !pipeline_prepares);
    lost = lose_on_pipeline_flush = 0;
    assert(vk_sync_progress_prepare_pipeline(prepare_pipeline, NULL) == VK_SYNC_PROGRESS_STOPPED);
    assert(recording_scene == 9 && !recorder_parked && stopped && pipeline_flushes == 2 && pipeline_prepares == 1);
    stopped = 0;
    entrant_started = CreateEventW(NULL, FALSE, FALSE, NULL);
    entrant_entered = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE other = NULL;
    assert(vk_sync_progress_prepare_pipeline(prepare_pipeline, &other) == VK_SYNC_PROGRESS_COMPLETE);
    assert(recording_scene == 9 && !recorder_parked && pipeline_flushes == 3 && pipeline_prepares == 2);
    assert(issued == 8 && queued_v == 6 && done == 5 && splits == 3 && markers == 2);
    assert(WaitForSingleObject(entrant_entered, 10) == WAIT_TIMEOUT); // resume still holds sub_lock
    recording_scene = 0;
    plat_mutex_unlock(&sub_lock);
    assert(WaitForSingleObject(entrant_entered, 1000) == WAIT_OBJECT_0);
    assert(WaitForSingleObject(other, 1000) == WAIT_OBJECT_0);
    CloseHandle(other);
    CloseHandle(entrant_started);
    CloseHandle(entrant_entered);
    assert(vk_sync_try_provider_idle());
    vk_sync_end_provider_idle();
    stopped = 0;
    stop_during_wait = 1;
    assert(wait_executed_signal(&context, 9, UINT64_MAX) == VK_TIMEOUT && executed_waits == 1 && stopped);
    assert(wait_executed_signal(&context, 6, UINT64_MAX) == VK_SUCCESS && executed_waits == 2);
    stopped = stop_during_wait = 0;
    assert(wait_executed_signal(&context, 9, UINT64_C(230000000)) == VK_TIMEOUT && executed_waits == 5);

    plat_mutex_lock(&sub_lock);
    recording_scene = ex.fence = 9;
    x_cur = &ex;
    ex.cb = 99;
    rw_chunk = 1;
    assert(vk_exec_graphics_pool_progress(&ex, 5) == VK_SYNC_PROGRESS_UNAVAILABLE && !drains);
    rw_chunk = 0;
    assert(vk_exec_graphics_pool_progress(&ex, 9) == VK_SYNC_PROGRESS_UNAVAILABLE && !drains);
    assert(vk_exec_graphics_pool_progress(&ex, 8) == VK_SYNC_PROGRESS_UNAVAILABLE && older_waits == 2);
    assert(vk_exec_graphics_pool_progress(&ex, 5) == VK_SYNC_PROGRESS_COMPLETE && older_waits == 2);
    assert(vk_exec_graphics_pool_progress(&ex, 6) == VK_SYNC_PROGRESS_COMPLETE && older_waits == 3);
    assert(!pass_ends && !tail_adoptions && ex.cb == 99);
    fail_drain = 1;
    assert(vk_exec_graphics_pool_progress(&ex, 0) == VK_SYNC_PROGRESS_STOPPED);
    fail_drain = recording_failed = 0;
    assert(vk_exec_graphics_pool_progress(&ex, 0) == VK_SYNC_PROGRESS_UNAVAILABLE && ex.cb == 99);
    assert(!pass_ends && !tail_adoptions && markers == 2 && splits == 3);

    ex.recorded = part_start = 10;
    ordinary_parts = covered_ordinary_parts;
    assert(vk_exec_graphics_pool_progress(&ex, 0) == VK_SYNC_PROGRESS_UNAVAILABLE && markers == 2);
    ordinary_parts++;
    handed_scene_v = 9;
    assert(vk_exec_graphics_pool_progress(&ex, 0) == VK_SYNC_PROGRESS_COMPLETE && markers == 3);
    assert(!pass_ends && !tail_adoptions && ex.cb == 99 && registration_finishes == 3);
    assert(vk_exec_graphics_pool_progress(&ex, 0) == VK_SYNC_PROGRESS_UNAVAILABLE && markers == 3);

    ex.recorded++;
    fail_pass_end = 1;
    assert(vk_exec_graphics_pool_progress(&ex, 0) == VK_SYNC_PROGRESS_STOPPED && splits == 3);
    assert(pass_ends == 1 && registration_finishes == 3 && ex.cb == 99);
    fail_pass_end = recording_failed = 0;
    stop_during_wait = 1;
    assert(vk_exec_graphics_pool_progress(&ex, 0) == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT);
    assert(part_start == ex.recorded && pass_ends == 2 && splits == 4 && tail_adoptions == 1 && ex.cb == 24);
    assert(ex.dirty == VK_EXEC_DIRTY_ALL && !ex.rt_resolved && !split_draws && split_at == INT_MAX && part_t0 == elapsed_ns);
    assert(recording_scene == 9 && !recorder_parked && registration_finishes == 3 && issued == 8 && queued_v == 6);
    stopped = stop_during_wait = 0;
    ex.recorded++;
    assert(vk_exec_graphics_pool_progress(&ex, 0) == VK_SYNC_PROGRESS_COMPLETE);
    assert(part_start == ex.recorded && pass_ends == 3 && splits == 5 && tail_adoptions == 2 && ex.cb == 25);
    assert(recording_scene == 9 && registration_finishes == 4 && issued == 8 && queued_v == 6);
    recording_scene = 0;
    plat_mutex_unlock(&sub_lock);
    puts("recorder progress: exact graphics pool handoff, private prefix/empty marker, tail adoption, exclusive park and capacity passed");
    return 0;
}
'''

cc = Path(os.environ["CC"])
env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
work = ROOT / "build/test"
work.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix="recorder-progress-", dir=work) as temporary:
    fixture = Path(temporary) / "progress.c"
    walker = "\n".join(function(WALKER, name) for name in ("progress_adopt_tail", "vk_exec_graphics_pool_progress"))
    fixture.write_text(prefix + "\n" + "\n".join(function(SOURCE, name) for name in names) + "\n" + walker + "\n" + cases)
    exe = fixture.with_suffix(".exe")
    subprocess.run([str(cc), "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-fsanitize-trap=all", "-I", str(ROOT / "runtime"),
                    str(fixture), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
