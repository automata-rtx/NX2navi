#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "vk_regular_buffer_layout.h"

typedef struct Arena {
    struct Arena *next, *active_next;
    uint64_t fence;
    uint32_t refs;
} Arena;
static Arena *active_arenas, *free_arenas;
static SRWLOCK free_lock = SRWLOCK_INIT;
static void plat_mutex_lock(SRWLOCK *lock) { AcquireSRWLockExclusive(lock); }
static void plat_mutex_unlock(SRWLOCK *lock) { ReleaseSRWLockExclusive(lock); }
_Noreturn static void rt_fatal(const char *error) { fprintf(stderr, "%s\n", error); exit(1); }

#include "production_arena_release.inc"

typedef void *VkBuffer;
typedef enum { REGULAR_STORAGE_ARENA } VkRegularBufferStorage;
typedef struct RegularBufferBatchUse {
    struct RegularBufferBatchUse *next;
    void *storage;
    VkRegularBufferStorage kind;
    VkBuffer buffer;
} RegularBufferBatchUse;
enum { TEXTURE_BATCH_RECORDING, TEXTURE_BATCH_SEALED, TEXTURE_BATCH_HANDED, TEXTURE_BATCH_ABANDONED };
typedef struct TextureUseBatch {
    uint64_t id, fence;
    uint32_t handover;
    RegularBufferBatchUse *buffers;
} TextureUseBatch;
static TextureUseBatch *recording;
static SRWLOCK batch_lock = SRWLOCK_INIT;
static void lock(void) { plat_mutex_lock(&batch_lock); }
static void unlock(void) { plat_mutex_unlock(&batch_lock); }
static uint64_t vk_exec_recording_fence(void) { return recording->fence; }
static TextureUseBatch *texture_use_active(uint64_t fence, int create) {
    return create && recording->fence == fence ? recording : NULL;
}
static void vk_regular_buffer_storage_retain(void *owner, VkRegularBufferStorage kind) {
    (void)kind;
    vk_regular_snapshot_retain(owner);
}
static void vk_regular_buffer_storage_release(void *owner, VkRegularBufferStorage kind) {
    (void)kind;
    vk_regular_snapshot_release(owner);
}
static int vk_regular_buffer_trace(void) { return 0; }
static void rt_log(const char *fmt, ...) { (void)fmt; }
#include "production_batch.inc"

typedef struct { int selected, peak; } RcVmaDependency;
typedef int RcBudgetReadiness;
typedef int RcBudgetProgress;
static uint64_t handed_fence, done_fence, ticks;
static int spare, readiness, refreshes, wait_calls, collect_calls;
static int vk_device_is_lost(void) { return 0; }
static uint64_t vk_sync_handed_final_fence(void) { return handed_fence; }
static uint64_t vk_sync_fence_done(void) { return done_fence; }
static uint64_t kern_now_ns(void) { return ticks; }
static int vk_sync_fence_wait(uint64_t fence, uint64_t timeout) {
    ticks += timeout;
    done_fence = fence;
    wait_calls++;
    return 1;
}
static void vk_mem_collect(void) { if (collect_calls++ == 1) spare = 1; }
static void resource_core_budget_refresh(void) { refreshes++; }
static void resource_core_budget_wait(int ms) { ticks += (uint64_t)ms * 1000000u; }
static void resource_core_budget_readiness(int required, RcBudgetReadiness *out) {
    *out = required && readiness;
}
static int resource_core_vma_dependency_ready(const RcVmaDependency *dep, const RcBudgetReadiness *sample) {
    return dep->selected && *sample;
}
static void resource_core_budget_service(int required, const int *peak, RcBudgetProgress *out) {
    *out = required && *peak;
}
static int has_spare(void *state) { return *(const int *)state; }
#include "production_progress.inc"

#define REQUIRE(cond) do { if (!(cond)) { fprintf(stderr, "line %d: %s\n", __LINE__, #cond); return 1; } } while (0)

int main(void) {
    REQUIRE(regular_index_size(0, 36) == 36 && regular_index_size(1, 36) == 72);
    REQUIRE(regular_index_size(2, UINT32_MAX) == (uint64_t)UINT32_MAX * 4);
    REQUIRE(!regular_index_size(-1, 36) && !regular_index_size(3, 36) && !regular_index_size(2, 0));
    uint8_t guest_line[] = {0, 1, 254, 255, 3, 255, 240};
    uint8_t original[5];
    memcpy(original, guest_line + 1, sizeof original);
    memset(guest_line + 1, 0x67, sizeof original);
    uint16_t output[] = {0x42aa, 0, 0, 0, 0, 0, 0x42aa};
    regular_index_widen(output + 1, original, sizeof original, 1);
    const uint16_t expected[] = {0x42aa, 1, 254, UINT16_MAX, 3, UINT16_MAX, 0x42aa};
    REQUIRE(memcmp(output, expected, sizeof expected) == 0);
    regular_index_widen(output + 1, original, sizeof original, 0);
    REQUIRE(output[3] == 255 && output[5] == 255 && output[0] == 0x42aa && output[6] == 0x42aa);
    regular_index_widen(output + 1, guest_line + 1, sizeof original, 1);
    REQUIRE(output[1] == 0x67 && output[5] == 0x67);

    Arena old = {.fence=7, .refs=3}, new = {.fence=8, .refs=1, .active_next=&old};
    active_arenas = &new;
    vk_regular_snapshot_release(&old); // The submit capture ends.
    REQUIRE(old.refs == 2 && !free_arenas && old.fence == 7 && new.active_next == &old);
    vk_regular_snapshot_release(&old); // A second recording releases its use.
    REQUIRE(old.refs == 1 && !free_arenas && old.fence == 7 && new.active_next == &old);
    vk_regular_snapshot_release(&new);
    REQUIRE(active_arenas == &old && free_arenas == &new && !new.fence);
    vk_regular_snapshot_release(&old); // Last original consumer. The old allocation becomes reusable once.
    REQUIRE(!active_arenas && free_arenas == &old && old.next == &new && !old.fence && !old.refs);

    Arena shared = {.fence=10, .refs=1};
    active_arenas = &shared;
    TextureUseBatch handed = {.id=2, .fence=10};
    TextureUseBatch canceled = {.id=3, .fence=10};
    recording = &handed;
    REQUIRE(vk_regular_buffer_execute_use(&shared, REGULAR_STORAGE_ARENA, &shared) == 2 && shared.refs == 2);
    REQUIRE(vk_regular_buffer_execute_use(&shared, REGULAR_STORAGE_ARENA, &shared) == 2 && shared.refs == 2);
    recording = &canceled;
    REQUIRE(vk_regular_buffer_execute_use(&shared, REGULAR_STORAGE_ARENA, &shared) == 3 && shared.refs == 3);
    vk_regular_snapshot_release(&shared);
    canceled.handover = TEXTURE_BATCH_ABANDONED;
    regular_buffer_batch_release(&canceled);
    REQUIRE(shared.refs == 1 && active_arenas == &shared && free_arenas == &old);
    handed.handover = TEXTURE_BATCH_HANDED;
    regular_buffer_batch_release(&handed);
    REQUIRE(!shared.refs && !active_arenas && free_arenas == &shared);

    const RcVmaDependency selected = {.selected=1, .peak=256};
    handed_fence = 8;
    REQUIRE(!vk_regular_buffer_progress(&selected, 10, 10, has_spare, &spare) && !wait_calls);
    REQUIRE(!vk_regular_buffer_progress(&selected, 10, 9, has_spare, &spare) && !wait_calls);
    REQUIRE(vk_regular_buffer_progress(&selected, 10, 8, has_spare, &spare));
    REQUIRE(wait_calls == 2 && done_fence == 8 && collect_calls == 2 && spare && refreshes > 2);
    puts("regular buffer host: exact extents, restart, old bytes, per-part custody and handed capacity progress passed");
    return 0;
}
