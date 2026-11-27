#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

typedef struct { uint64_t fence; void (*fn)(void *); void *arg; void (*cancel)(void *, int); } Pending;
typedef struct { VkCommandBuffer cb; uint64_t fence; } CmdSlot;
typedef struct VkExec { VkCommandBuffer cb; uint64_t fence, recorded; } VkExec;
typedef struct { VkQueue gfx_queue; VkDevice device; } VkCtx;
static VkCtx ctx;
typedef enum { VK_SYNC_PROGRESS_UNAVAILABLE, VK_SYNC_PROGRESS_COMPLETE, VK_SYNC_PROGRESS_STOPPED,
               VK_SYNC_PROGRESS_STOPPED_AFTER_CUT } VkSyncProgressResult;
enum { VK_SYNC_PART_UNAVAILABLE, VK_SYNC_PART_OWNED, VK_SYNC_PART_ALREADY_OWNED, PART_CBS = 254, PW_SPLIT = 3 };

static _Thread_local uint64_t recording_scene;
static VkCommandBuffer part_cbs[PART_CBS];
static VkSemaphore progress_tl = (VkSemaphore)(uintptr_t)99;
static uint64_t progress_next, ordinary_parts, covered_ordinary_parts, handed_scene_v, part_start;
static int npart_cbs, cur_slot, stop, lost, fail_recording, rw_chunk;
static int marker_count, wait_result, stop_on_wait, updates, pool_updates, parked, drains;
static CmdSlot slots[1];
static int st_lock, res_lock, cv_work;
static uint64_t done;
static Pending *queue, *rqueue;
static int qhead, qn, qcap, rqhead, rqn;
static VkExec *x_cur;
static VkCommandBuffer worker_to_append;
static VkCommandBuffer split_part(int exec, uint64_t value, uint64_t keep_open_ordinal);

static void plat_mutex_lock(int *m) { assert(!*m); *m = 1; }
static void plat_mutex_unlock(int *m) { assert(*m); *m = 0; }
static void plat_cond_broadcast(int *c) { (void)c; }
static VkCtx *vk_ctx(void) { return &ctx; }
static int vk_device_is_lost(void) { return lost; }
static int vk_sync_stopping(void) { return stop; }
static int progress_stopped(void) { return stop || lost; }
static int vk_exec_recording_failed(void) { return fail_recording; }
#define rt_fatal(...) abort()
#define CB(v) ((VkCommandBuffer)(uintptr_t)(v))

static uint64_t recorder_park(void) {
    assert(!parked && recording_scene);
    parked = 1;
    uint64_t scene = recording_scene;
    recording_scene = 0;
    return scene;
}
static void recorder_resume(uint64_t scene) { assert(parked); parked = 0; recording_scene = scene; }
static void vk_device_lost_poll(void) {}
static void vk_device_lost_check(VkResult status, const char *what) { (void)status; (void)what; }
static void vk_exec_draw_update_prefix_completed(VkExec *ex, uint64_t scene) {
    assert(parked && ex->fence == scene);
    ++updates;
}
static void vk_exec_pool_registration_prefix_complete(uint64_t scene) { assert(parked && scene); ++pool_updates; }
static void group_drain(VkExec *ex, int why) {
    assert(ex == x_cur && why == PW_SPLIT);
    ++drains;
    if (worker_to_append) {
        part_cbs[npart_cbs++] = worker_to_append;
        worker_to_append = VK_NULL_HANDLE;
    }
}
static int queue_submit(VkCtx *c, const VkSubmitInfo2 *si, uint64_t fence, uint64_t scene, void *uses, int stop_before) {
    assert(c == &ctx && !fence && !scene && !uses && !stop_before);
    assert(si->commandBufferInfoCount == 0 && si->signalSemaphoreInfoCount == 1);
    assert(si->pSignalSemaphoreInfos->value == progress_next);
    ++marker_count;
    return 1;
}
VKAPI_ATTR VkResult VKAPI_CALL vkWaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo *wait, uint64_t timeout) {
    assert(device == ctx.device && parked && timeout == UINT64_C(100000000));
    assert(wait->semaphoreCount == 1 && *wait->pSemaphores == progress_tl && *wait->pValues == progress_next);
    if (stop_on_wait) stop = 1;
    return (VkResult)wait_result;
}

typedef struct { const char *step, *gate; int finished, result; uint64_t value; } PhaseEvent;
static PhaseEvent phases[12];
static unsigned phase_count;
static int trace_prefix;
static void trace_phase(const char *step,int finished,int result,uint64_t value,const char *gate) {
    if (!trace_prefix) return;
    assert(phase_count < sizeof phases / sizeof phases[0]);
    phases[phase_count++] = (PhaseEvent){step,gate,finished,result,value};
}
#define VK_POOL_FALLBACK_EVENT(step, finished, result, value, bytes, gate) trace_phase(step, finished, result, value, gate)

#include "command_part_ownership.inc"

typedef struct { int completed, cancelled, may_have_executed, heap; } Owner;
static void on_done(void *arg) { assert(!st_lock); ++((Owner *)arg)->completed; }
static void on_cancel(void *arg, int maybe) {
    assert(!st_lock);
    Owner *owner = arg;
    ++owner->cancelled;
    owner->may_have_executed = maybe;
}
static int heap_matches(void *arg, void *context) {
    assert(st_lock);
    return ((const Owner *)arg)->heap == *(const int *)context;
}

static VkExec begin_scene(uint64_t scene, VkCommandBuffer cb) {
    assert(!part_owners && !recording_scene && !npart_cbs && !parked);
    recording_scene = scene;
    slots[0] = (CmdSlot){cb, scene};
    return (VkExec){cb, scene, 1};
}

static void attempt_part(int with_current) {
    VkCommandBufferSubmitInfo list[PART_CBS + 2];
    VkSubmitInfo2 submit = {.commandBufferInfoCount = part_list(list, CB(500), slots[0].cb, with_current),
                            .pCommandBufferInfos = list};
    part_owners_submit(&submit);
}

static VkCommandBuffer split_part(int exec, uint64_t value, uint64_t keep_open_ordinal) {
    assert(!exec && value == progress_next && !keep_open_ordinal);
    attempt_part(1);
    part_owners_handoff(1);
    handed_scene_v = recording_scene;
    slots[0].cb = CB((uintptr_t)slots[0].cb + 1);
    return slots[0].cb;
}

static void close_scene(void) { part_owners_close(); recording_scene = 0; x_cur = NULL; }

int main(void) {
    VkCommandBuffer resume = VK_NULL_HANDLE;
    uint32_t count = 0;
    int heap = 4;
    Owner unrelated = {0}, main_cb = {.heap = 4}, worker = {.heap = 4}, later = {.heap = 5};
    Owner abandoned = {0}, previous = {0}, same_owner = {.heap = 4};
    VkExec ex = begin_scene(10, CB(100));
    x_cur = &ex;
    assert(vk_completion_add_part_owned(9, ex.cb, on_done, on_cancel, &main_cb, 20) == VK_SYNC_PART_UNAVAILABLE);
    assert(vk_completion_add_part_owned(10, CB(101), on_done, on_cancel, &main_cb, 20) == VK_SYNC_PART_UNAVAILABLE);
    assert(vk_completion_add_part_owned(10, ex.cb, on_done, on_cancel, &main_cb, 20) == VK_SYNC_PART_OWNED);
    assert(vk_completion_add_part_owned(10, ex.cb, on_done, on_cancel, &main_cb, 20) == VK_SYNC_PART_ALREADY_OWNED);
    assert(vk_completion_add_part_owned(10, ex.cb, on_done, on_cancel, &same_owner, 0) == VK_SYNC_PART_OWNED);
    part_worker.cb = CB(200);
    part_worker.scene = 10;
    assert(vk_completion_add_part_owned(10, ex.cb, on_done, on_cancel, &worker, 30) == VK_SYNC_PART_UNAVAILABLE);
    assert(vk_completion_add_part_owned(10, CB(200), on_done, on_cancel, &worker, 30) == VK_SYNC_PART_OWNED);
    part_worker.cb = VK_NULL_HANDLE;
    worker_to_append = CB(200);
    // Until its finished command buffer is appended the worker's bytes are excluded. The actual wrapper drains it.
    assert(vk_completion_part_reclaim_bytes(10, ex.cb, 0, on_done, heap_matches, &heap, &count) == 20 && count == 1);
    assert(vk_completion_part_reclaim_bytes(10, ex.cb, 0, NULL, heap_matches, &heap, &count) == 0 && count == 0);
    assert(vk_exec_graphics_pool_reclaimable(&ex, on_done, heap_matches, &heap, &count) == 50 && count == 2 && drains == 1);
    vk_completion_add_owned(10, on_done, on_cancel, &unrelated);
    vk_completion_add_owned(9, on_done, on_cancel, &previous);
    trace_prefix = 1;
    assert(progress_split(&ex, &resume, 0, 0) == VK_SYNC_PROGRESS_COMPLETE && resume == CB(101));
    trace_prefix = 0;
    if (TEST_PHASE_TRACE) {
        static const char *const expect[] = {"queue-prefix-submit", "queue-prefix-wait", "prefix-retirement"};
        assert(phase_count == 6);
        for (unsigned i = 0; i < phase_count; ++i) {
            assert(!strcmp(phases[i].step,expect[i/2]) && phases[i].finished == (int)(i%2));
            assert(phases[i].value == 1 && !phases[i].gate);
        }
        assert(phases[3].result == VK_SUCCESS && phases[5].result == VK_SYNC_PROGRESS_COMPLETE);
    }
    assert(main_cb.completed == 1 && worker.completed == 1 && same_owner.completed == 1);
    assert(!unrelated.completed && !previous.completed && updates == 1 && pool_updates == 1);
    ex.cb = resume;
    assert(vk_completion_add_part_owned(10, ex.cb, on_done, on_cancel, &later, 40) == VK_SYNC_PART_OWNED);
    assert(vk_completion_part_reclaim_bytes(10, ex.cb, 0, on_done, heap_matches, &heap, &count) == 0 && count == 0);

    // No current tail commands in the previously handed exec split: an empty marker covers only the old part.
    attempt_part(1);
    part_owners_handoff(1);
    ex.cb = slots[0].cb = CB(102);
    assert(vk_completion_add_part_owned(10, ex.cb, on_done, on_cancel, &abandoned, 100) == VK_SYNC_PART_OWNED);
    assert(vk_completion_part_reclaim_bytes(10, ex.cb, 1, on_done, NULL, NULL, &count) == 40 && count == 1);
    assert(progress_split(&ex, &resume, 1, 0) == VK_SYNC_PROGRESS_COMPLETE && !resume && marker_count == 1);
    assert(later.completed == 1 && !abandoned.completed && !abandoned.cancelled);
    assert(progress_split(&ex, &resume, 1, 0) == VK_SYNC_PROGRESS_UNAVAILABLE && marker_count == 1);
    attempt_part(0); // Normal final signal, with an omitted/dropped current tail.
    close_scene();
    pending_dispose_remaining(10, 10, 0);
    assert(abandoned.cancelled == 1 && !abandoned.may_have_executed);
    assert(unrelated.completed == 1 && previous.completed == 1 && main_cb.completed == 1 && worker.completed == 1);

    Owner uncertain = {0}, skipped = {0}, final = {0};
    ex = begin_scene(11, CB(300));
    assert(vk_completion_add_part_owned(11, ex.cb, on_done, on_cancel, &uncertain, 20) == VK_SYNC_PART_OWNED);
    attempt_part(1); // A true ambiguous driver return never reaches part_owners_handoff.
    ex.cb = slots[0].cb = CB(301);
    assert(vk_completion_add_part_owned(11, ex.cb, on_done, on_cancel, &skipped, 30) == VK_SYNC_PART_OWNED);
    part_owners_prefix_complete(11); // An older marker cannot free an unconfirmed handoff or any unissued owner.
    assert(!uncertain.completed && !skipped.completed);
    close_scene();
    pending_dispose_remaining(10, 11, 0);
    assert(!uncertain.cancelled && !skipped.cancelled); // Possible queue entry, no actual drain proof.
    pending_dispose_remaining(10, 11, 1);
    assert(uncertain.cancelled == 1 && uncertain.may_have_executed);
    assert(skipped.cancelled == 1 && !skipped.may_have_executed);

    ex = begin_scene(12, CB(400));
    assert(vk_completion_add_part_owned(12, ex.cb, on_done, on_cancel, &skipped, 10) == VK_SYNC_PART_OWNED);
    attempt_part(1);
    part_owners_handoff(0); // Known stop before handoff, even if an unrelated owner made this scene possible.
    close_scene();
    pending_dispose_remaining(11, 12, 1);
    assert(skipped.cancelled == 2 && !skipped.may_have_executed);

    ex = begin_scene(13, CB(600));
    assert(vk_completion_add_part_owned(13, ex.cb, on_done, on_cancel, &final, 17) == VK_SYNC_PART_OWNED);
    attempt_part(1); // Last part may still be batched until its actual guest fence advances.
    close_scene();
    pending_dispose_remaining(12, 13, 0);
    assert(!final.completed && !final.cancelled);
    pending_dispose_remaining(13, 13, 0);
    assert(final.completed == 1 && !final.cancelled);

    Owner interrupted = {0};
    ex = begin_scene(14, CB(700));
    assert(vk_completion_add_part_owned(14, ex.cb, on_done, on_cancel, &interrupted, 23) == VK_SYNC_PART_OWNED);
    wait_result = VK_TIMEOUT;
    stop_on_wait = 1;
    trace_prefix = 1;
    unsigned before_interrupted = phase_count;
    assert(progress_split(&ex, &resume, 0, 0) == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT && resume == CB(701));
    trace_prefix = 0;
    if (TEST_PHASE_TRACE) {
        const PhaseEvent *last = &phases[phase_count-1];
        assert(phase_count == before_interrupted + 4 && last->finished && last->result == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT);
        assert(!strcmp(last->step,"queue-prefix-wait") && !strcmp(last->gate,"stopped"));
    }
    assert(!interrupted.completed && !interrupted.cancelled);
    close_scene();
    pending_dispose_remaining(13, 14, 0);
    assert(!interrupted.completed && !interrupted.cancelled);
    pending_dispose_remaining(13, 14, 1);
    assert(interrupted.cancelled == 1 && interrupted.may_have_executed);

    Owner never_handed = {0};
    stop = 0; // Independent fresh recorder before the modeled loss below.
    ex = begin_scene(15, CB(800));
    assert(vk_completion_add_part_owned(15, ex.cb, on_done, on_cancel, &never_handed, 17) == VK_SYNC_PART_OWNED);
    attempt_part(1); // Last submit only batched on the CPU. Loss abandons it; another scene was last handed.
    close_scene();
    pending_dispose_remaining(13, 14, 0);
    assert(never_handed.cancelled == 1 && !never_handed.may_have_executed);
    assert(!qn);
    free(queue);
    puts("exact primary and worker prefix retirement, matching pressure, stopped waits, final and ambiguous/cancel passed");
    return 0;
}
