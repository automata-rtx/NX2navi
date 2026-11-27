
#include <stdint.h>
#include <assert.h>
#include <stdio.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { void *effect; uint64_t fence, resource_op, resource_next, recorded; VkCommandBuffer cb; unsigned dirty; } VkExec;
typedef struct { VkQueue gfx_queue; VkDevice device; } VkCtx;
typedef struct { VkCommandBuffer cb; uint64_t fence; } CmdSlot;
#define PART_CBS 6
typedef struct { int handover, completed; } TextureEffectPart;
typedef struct TextureUseBatch { struct TextureUseBatch *next; uint64_t queue_point; int handover; TextureEffectPart *effect_part; } TextureUseBatch;
enum { TEXTURE_BATCH_SEALED, TEXTURE_BATCH_HANDED, TEXTURE_BATCH_ABANDONED, VK_EXEC_DIRTY_ALL=0xffff, PW_SPLIT };
static int lost, worker, registry_open, unrecorded, queue_locked, texture_locked, hold_flush, marker_submit, wait_calls;
static int marks, actual_success, poll_lost, restarts, ndraw_barriers, group_drains, pass_ends, sync_splits, n_parts;
static int sampler_completed_call;
typedef struct { VkCommandBuffer commands[PART_CBS + 2]; uint32_t count; } DescriptorPrefixCommands;
static uint64_t part_start, part_t0;
static uint64_t cur_fence = 41, actual_queue_point = 30, descriptor_prefix_marker;
static VkSemaphore descriptor_prefix_timeline = (VkSemaphore)(uintptr_t)93;
static int split_draws, cur_slot;
static CmdSlot slots[4];
static int nslots=4;
static VkExec replay;
static VkExec *x_cur = &replay;
static void *rw_chunk;
static void *observed_scope = &replay;
static VkCtx context = {(VkQueue)(uintptr_t)128, (VkDevice)(uintptr_t)129};
static RcRegistryPosition last_closed;
static TextureEffectPart native_parts[4];
static TextureUseBatch batches[4];
static struct { TextureUseBatch *sealed_head; } texture_uses;
static void lock(void) { assert(!texture_locked && !queue_locked); texture_locked=1; }
static void unlock(void) { assert(texture_locked); texture_locked=0; }
static int vk_device_is_lost(void) { return lost; }
static VkCtx *vk_ctx(void) { return &context; }
static int vk_exec_effects_prefix_unrecorded(void) { return unrecorded; }
static void *rc_registry_runtime(void) { return &registry_open; }
static int rc_registry_position_open(void *registry, RcRegistryPosition read) {
 assert(registry==&registry_open);
 return registry_open && read.scene==41 && read.ordinal==14;
}
static void group_drain(VkExec *ex, int why) { assert(ex==&replay && why==PW_SPLIT); group_drains++; }
static void *vk_exec_effects_enter(void *scope) {
 void *previous=observed_scope; observed_scope=scope; return previous;
}
static void vk_exec_effects_leave(void *scope) { observed_scope=scope; }
static void vk_exec_pass_end(VkExec *ex) {
 assert(ex==&replay && !ex->resource_op && !observed_scope); pass_ends++;
}
static void vk_exec_barrier(VkExec *ex) { assert(ex==&replay && !ex->resource_op && !observed_scope); }
static int vk_exec_draw_prefix_host_barrier(VkExec *ex) {
 assert(ex==&replay && ex->resource_op==7 && observed_scope==&replay); ndraw_barriers++; return marks;
}
static VkCommandBuffer split_part(int exec, RcRegistryPosition through, DescriptorPrefixCommands *prefix) {
 assert(!exec && through.scene==41 && through.ordinal==13);
 assert(!texture_locked && !queue_locked && observed_scope==&replay && replay.resource_op==7);
 last_closed=through; sync_splits++; hold_flush=1;
 prefix->count=3;
 prefix->commands[0]=slots[cur_slot].cb;
 prefix->commands[1]=slots[1].cb;
 prefix->commands[2]=(VkCommandBuffer)(uintptr_t)99; // worker pool
 cur_slot=2;
 return slots[cur_slot].cb;
}
static void vk_queue_lock_raw(void) { assert(!queue_locked && !texture_locked); queue_locked=1; }
static void vk_queue_unlock(void) { assert(queue_locked); queue_locked=0; }
static void hold_flush_locked(VkCtx *c) {
 assert(c==&context && queue_locked && !texture_locked);
 if(hold_flush) { actual_queue_point++; hold_flush=0; }
}
VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit2(VkQueue queue, uint32_t count,
                                              const VkSubmitInfo2 *submits, VkFence fence) {
 assert(queue==context.gfx_queue && queue_locked && !texture_locked && !fence && count==1);
 assert(submits[0].commandBufferInfoCount==0 && submits[0].signalSemaphoreInfoCount==1);
 const VkSemaphoreSubmitInfo *signal=submits[0].pSignalSemaphoreInfos;
 assert(signal->semaphore==descriptor_prefix_timeline && signal->value==descriptor_prefix_marker);
 assert(signal->stageMask==VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
 marker_submit++; return actual_success ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}
VKAPI_ATTR VkResult VKAPI_CALL vkWaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo *wait, uint64_t timeout) {
 assert(device==context.device && !queue_locked && !texture_locked && timeout==20000000);
 assert(wait->semaphoreCount==1 && *wait->pSemaphores==descriptor_prefix_timeline);
 assert(marker_submit && *wait->pValues==descriptor_prefix_marker);
 return ++wait_calls==1 ? VK_TIMEOUT : VK_SUCCESS;
}
static void vk_device_lost_check(VkResult result,const char *name) {
 assert(name && (result==VK_TIMEOUT || result==VK_SUCCESS || result==VK_ERROR_OUT_OF_HOST_MEMORY));
}
static void vk_device_lost_poll(void) { assert(!queue_locked && !texture_locked); lost=poll_lost; }
static void vk_texture_sampler_prefix_complete(uint64_t point) {
 assert(!queue_locked && !texture_locked && point==actual_queue_point && wait_calls==2); sampler_completed_call++;
}
static uint64_t kern_now_ns(void) { return 1; }
static void vk_exec_draw_new_cb(void) { restarts++; }

void vk_texture_effect_parts_complete_before(uint64_t queue_point) {
    lock();
    for (TextureUseBatch *batch = texture_uses.sealed_head; batch; batch = batch->next)
        if (batch->effect_part && __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE) == TEXTURE_BATCH_HANDED &&
            batch->queue_point && batch->queue_point <= queue_point)
            __atomic_store_n(&batch->effect_part->completed, 1, __ATOMIC_RELEASE);
    unlock();
}
static void descriptor_prefix_recycle(const DescriptorPrefixCommands *prefix, uint64_t scene) {
    // The recorder still owns the same scene. Worker command pools retain their separate scene-fence ownership.
    for (int slot = 0; slot < nslots; slot++) {
        if (slot == cur_slot || slots[slot].fence != scene) continue;
        for (uint32_t i = 0; i < prefix->count; i++) {
            if (prefix->commands[i] == slots[slot].cb) {
                slots[slot].fence = 0;
                break;
            }
        }
    }
}
int vk_sync_descriptor_prefix(VkCommandBuffer current, VkCommandBuffer *tail, RcRegistryPosition through,
                              int has_commands, uint64_t *completed_queue_point) {
    *tail = VK_NULL_HANDLE;
    *completed_queue_point = 0;
    if (!descriptor_prefix_timeline || vk_device_is_lost() || !through.scene || through.scene != cur_fence ||
        current != slots[cur_slot].cb) return 0;
    VkCtx *c = vk_ctx();
    DescriptorPrefixCommands prefix = {0};
    if (has_commands) *tail = split_part(0, through, &prefix);

    // The recorder owns the original scene. The queue lock only seals the earlier handoff and inserts the
    // same-queue marker. Waiting on it cannot let the current unsubmitted tail contribute to the proof.
    vk_queue_lock_raw();
    hold_flush_locked(c);
    if (vk_device_is_lost() || descriptor_prefix_marker == UINT64_MAX || !actual_queue_point) {
        vk_queue_unlock();
        return 0;
    }
    const uint64_t marker = ++descriptor_prefix_marker;
    const uint64_t point = actual_queue_point;
    const VkSemaphoreSubmitInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = descriptor_prefix_timeline, .value = marker, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    const VkSubmitInfo2 submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signal};
    VkResult result = vkQueueSubmit2(c->gfx_queue, 1, &submit, VK_NULL_HANDLE);
    vk_queue_unlock();
    if (result != VK_SUCCESS) {
        vk_device_lost_check(result, "submitting an earlier descriptor prefix");
        return 0;
    }
    const VkSemaphoreWaitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1, .pSemaphores = &descriptor_prefix_timeline, .pValues = &marker};
    do {
        result = vkWaitSemaphores(c->device, &wait, UINT64_C(20000000));
        vk_device_lost_check(result, "waiting for an earlier descriptor prefix");
    } while (result == VK_TIMEOUT && !vk_device_is_lost());
    if (result != VK_SUCCESS || vk_device_is_lost()) return 0;
    vk_device_lost_poll();
    if (vk_device_is_lost()) return 0;
    descriptor_prefix_recycle(&prefix, through.scene);
    vk_texture_effect_parts_complete_before(point);
    vk_texture_sampler_prefix_complete(point);
    *completed_queue_point = point;
    return 1;
}
int vk_exec_descriptor_prefix(VkExec *ex, RcRegistryPosition read, uint64_t *point) {
    *point = 0;
    if (!ex || x_cur != ex || rw_chunk || !ex->cb || !read.scene || read.scene != ex->fence ||
        !read.ordinal || read.ordinal != ex->resource_op * 2 || ex->resource_op != ex->resource_next ||
        !vk_exec_effects_prefix_unrecorded() ||
        !rc_registry_position_open(rc_registry_runtime(), read))
        return 0;
    group_drain(ex, PW_SPLIT);
    if (vk_device_is_lost()) return 0;
    int has_commands = ex->recorded != part_start;
    if (has_commands) {
        const uint64_t pending = ex->resource_op;
        void *effect = vk_exec_effects_enter(NULL);
        ex->resource_op = 0;
        vk_exec_pass_end(ex);
        vk_exec_barrier(ex);
        ex->resource_op = pending;
        vk_exec_effects_leave(effect);
    }
    has_commands |= vk_exec_draw_prefix_host_barrier(ex);
    VkCommandBuffer tail = VK_NULL_HANDLE;
    const RcRegistryPosition through = {read.scene, read.ordinal - 1};
    const int ready = vk_sync_descriptor_prefix(ex->cb, &tail, through, has_commands, point);
    if (tail) {
        ex->cb = tail;
        part_start = ex->recorded;
        part_t0 = kern_now_ns();
        split_draws = 0;
        ex->dirty = VK_EXEC_DIRTY_ALL;
        vk_exec_draw_new_cb();
        n_parts++;
    }
    return ready;
}

static void reset(void) {
 lost=worker=queue_locked=texture_locked=hold_flush=marker_submit=wait_calls=0;
 marks=poll_lost=restarts=ndraw_barriers=group_drains=pass_ends=sync_splits=n_parts=0;
 sampler_completed_call=0;
 registry_open=unrecorded=actual_success=1;
 part_start=10; cur_slot=0;
 for (unsigned i=0;i<4;i++) slots[i]=(CmdSlot){(VkCommandBuffer)(uintptr_t)(i+3),41};
 replay=(VkExec){0,41,7,7,12,slots[cur_slot].cb,0};
 observed_scope=&replay; rw_chunk=NULL; x_cur=&replay;
 last_closed=(RcRegistryPosition){0}; actual_queue_point=30;
 for (unsigned i=0; i<4; i++){
  unsigned state=i==1 ? TEXTURE_BATCH_ABANDONED : i==2 ? TEXTURE_BATCH_SEALED : TEXTURE_BATCH_HANDED;
  native_parts[i]=(TextureEffectPart){state,0};
  batches[i]=(TextureUseBatch){i+1<4?&batches[i+1]:NULL, i==3?32:29,state,&native_parts[i]};
 }
 texture_uses.sealed_head=batches;
}
static uint64_t run(int expected) {
 uint64_t point=99;
 assert(vk_exec_descriptor_prefix(&replay,(RcRegistryPosition){41,14},&point)==expected);
 assert(replay.fence==41 && replay.resource_op==7 && replay.resource_next==7 && observed_scope==&replay);
 return point;
}
int main(void) {
 reset();
 assert(run(1)==31 && last_closed.ordinal==13 && sync_splits==1 && pass_ends==1 && restarts==1);
 assert(native_parts[0].completed && !native_parts[1].completed && !native_parts[2].completed && !native_parts[3].completed);
 assert(!queue_locked && !texture_locked && sampler_completed_call==1 && wait_calls==2 && replay.dirty==VK_EXEC_DIRTY_ALL);
 assert(part_t0==1 && split_draws==0 && n_parts==1 && part_start==replay.recorded);
 assert(!slots[0].fence && !slots[1].fence && slots[2].fence==41 && slots[3].fence==41);
 reset(); replay.recorded=part_start; marks=1;
 assert(run(1)==31 && sync_splits==1 && pass_ends==0 && ndraw_barriers==1 && wait_calls==2);
 reset(); replay.recorded=part_start;
 assert(run(1)==30 && sync_splits==0 && pass_ends==0 && ndraw_barriers==1 && wait_calls==2);
 reset(); rw_chunk=&worker; assert(run(0)==0 && !marker_submit && !group_drains);
 reset(); registry_open=0; assert(run(0)==0 && !marker_submit && !group_drains);
 reset(); unrecorded=0; assert(run(0)==0 && !marker_submit && !group_drains);
 reset(); actual_success=0;
 assert(run(0)==0 && marker_submit==1 && !wait_calls && !sampler_completed_call && restarts==1 && !native_parts[0].completed);
 reset(); poll_lost=1;
 assert(run(0)==0 && wait_calls==2 && !sampler_completed_call && !native_parts[0].completed);
 assert(slots[0].fence==41 && slots[1].fence==41 && slots[2].fence==41);
 puts("8 exact host prefix cases passed");
}
