"""Host check of the mapped draw-scratch provider and its CbRes completion owners."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
from bind_recipe_check import function


def section(source, first, following):
    start = source.index(first)
    return source[start:source.index(following, start + len(first))]


def main():
    draw = (ROOT / 'runtime/vk_exec_draw.c').read_text()
    sync = (ROOT / 'runtime/vk_sync.c').read_text()
    vma = (ROOT / 'runtime/resource_core_vma.c').read_text()
    chunk_size = next(line for line in draw.splitlines() if line.startswith('#define CHUNK_BYTES '))
    owners = section(draw, '// ---- resources of one command buffer', 'typedef struct {\n    VkPipelineLayout layout;')
    provider = section(draw, 'static unsigned scratch_detach_spares(', 'static void cb_finish(')
    callbacks = '\n'.join(function(draw, name) for name in
                          ('grow', 'cb_finish', 'cb_done', 'cb_cancel', 'vk_exec_draw_new_cb', 'cb_res', 'scratch'))
    pending_type = next(line for line in sync.splitlines() if line.endswith('} Pending;'))
    pending = '\n'.join(function(sync, name) for name in
                        ('pending_push', 'vk_completion_add_owned', 'pending_disposable', 'pending_dispose',
                         'pending_dispose_queue', 'pending_dispose_remaining'))
    footprint = '\n'.join(function(vma, name) for name in ('allocation_cost', 'resource_core_vma_native_footprint'))

    fixture = r'''
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform/platform.h"
#include "resource_core_vma.h"
#include "resource_host_write.h"
#include "vk_exec.h"
#include "vk_gpa.h"
#include "vk_texture_lifetime.h"

#define RWT_COMPLETION(...)
#define RWT_CHAIN(...)

static VkCtx context;
static int context_ready = 1;
static unsigned context_reads;
VkCtx *vk_ctx(void) {
    context_reads++;
    return context_ready ? &context : NULL;
}
int plat_commit_counts_vram(void) { return 0; }

static PlatMutex *lock_stack[4];
static unsigned lock_depth;
void plat_mutex_lock(PlatMutex *lock) {
    assert(lock_depth < sizeof lock_stack / sizeof lock_stack[0]);
    for (unsigned i = 0; i < lock_depth; i++) assert(lock_stack[i] != lock);
    lock_stack[lock_depth++] = lock;
}
void plat_mutex_unlock(PlatMutex *lock) {
    assert(lock_depth && lock_stack[lock_depth - 1] == lock);
    lock_depth--;
}
void plat_cond_broadcast(PlatCond *condition) { (void)condition; }
void plat_cond_wait(PlatCond *condition, PlatMutex *lock) { (void)condition; (void)lock; abort(); }
void plat_once(PlatOnce *once, void (*fn)(void *), void *arg) {
    if (!once->state) {
        fn(arg);
        once->state = 2;
    }
}
void rt_log(const char *fmt, ...) { (void)fmt; }
_Noreturn void rt_fatal(const char *fmt, ...) { fprintf(stderr, "%s\n", fmt); abort(); }
uint64_t vk_mem_give_back(void) { abort(); }

static RcBudgetReclaimFn reclaim;
static void *reclaim_context;
static unsigned progress_calls;
RcAdmissionStatus resource_core_budget_register_reclaimer(RcBudgetProducer producer, uint32_t domains,
                                                          RcBudgetReclaimFn fn, void *arg) {
    assert(!lock_depth && !reclaim && producer == RC_BUDGET_BUFFER && fn);
    assert(domains & (1u << RC_BUDGET_RAM));
    assert(domains & (1u << RC_BUDGET_COMMIT));
    assert(domains & (1u << RC_BUDGET_GPU_FIRST));
    assert(!(domains & (1u << RC_BUDGET_STAGING)));
    reclaim = fn;
    reclaim_context = arg;
    return RC_ADMISSION_OK;
}
void resource_core_budget_progress(void) {
    assert(!lock_depth);
    progress_calls++;
}

enum { NATIVE_PADDING = 512 };
typedef struct {
    VkBuffer buffer;
    uint8_t *map;
    unsigned type;
    int live;
} Native;
static Native native[16];
static unsigned creates, destroys, native_type;
static int through_destroy_adapter;
VKAPI_ATTR VkResult VKAPI_CALL vmaCreateBuffer(VmaAllocator allocator, const VkBufferCreateInfo *buffer,
        const VmaAllocationCreateInfo *allocation, VkBuffer *out, VmaAllocation *owner, VmaAllocationInfo *info) {
    assert(context_ready && !lock_depth && allocator == context.vma && creates < sizeof native / sizeof native[0]);
    assert(buffer->usage == (VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT));
    assert(allocation->usage == VMA_MEMORY_USAGE_AUTO_PREFER_HOST);
    assert(allocation->flags & VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT);
    assert(allocation->flags & VMA_ALLOCATION_CREATE_MAPPED_BIT);
    assert((allocation->requiredFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
           (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
    Native *memory = &native[creates++];
    *memory = (Native){.buffer = (VkBuffer)(uintptr_t)creates, .map = malloc((size_t)buffer->size),
                       .type = native_type, .live = 1};
    assert(memory->map);
    *out = memory->buffer;
    *owner = (VmaAllocation)memory;
    *info = (VmaAllocationInfo){.size = buffer->size + NATIVE_PADDING, .memoryType = native_type, .pMappedData = memory->map};
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL vmaDestroyBuffer(VmaAllocator allocator, VkBuffer buffer, VmaAllocation owner) {
    Native *memory = (Native *)owner;
    assert(through_destroy_adapter && context_ready && !lock_depth && allocator == context.vma);
    assert(memory && memory->live && memory->buffer == buffer);
    memory->live = 0;
    free(memory->map);
    memory->map = NULL;
    destroys++;
}
void resource_core_vma_destroy_buffer(VmaAllocator allocator, VkBuffer buffer, VmaAllocation owner) {
    assert(!through_destroy_adapter);
    through_destroy_adapter = 1;
    vmaDestroyBuffer(allocator, buffer, owner);
    through_destroy_adapter = 0;
}

void vk_gpa_write_abandon(VkGpaWriteScope *scope, int may) { (void)scope; (void)may; abort(); }
void vk_gpa_write_complete(VkGpaWriteScope *scope, uint64_t fence) { (void)scope; (void)fence; abort(); }
void vk_gpa_write_cancel(VkGpaWriteScope *scope) { (void)scope; abort(); }
void resource_host_write_dispose(ResourceHostWrite *host, uint64_t fence, int may, int cpu_visible) {
    (void)host; (void)fence; (void)may; (void)cpu_visible; abort();
}
RcRegistry *rc_registry_runtime(void) { abort(); }
RcRegistryResult rc_registry_write_abandon(RcRegistry *r, RcRegistryWrite w, int may) {
    (void)r; (void)w; (void)may; abort();
}
RcRegistryResult rc_registry_write_cancel(RcRegistry *r, RcRegistryWrite w) { (void)r; (void)w; abort(); }
RcRegistryResult rc_registry_write_submit(RcRegistry *r, RcRegistryWrite w, uint64_t fence) {
    (void)r; (void)w; (void)fence; abort();
}
RcRegistryResult rc_registry_write_complete(RcRegistry *r, RcRegistryWrite w, int visible) {
    (void)r; (void)w; (void)visible; abort();
}
void vk_mem_recorded_provider_release(void *provider) { (void)provider; abort(); }
void vk_mem_buffer_write_completed(void *provider, VkBuffer buffer, uint64_t address, uint64_t size, int mirrored) {
    (void)provider; (void)buffer; (void)address; (void)size; (void)mirrored; abort();
}
VKAPI_ATTR VkResult VKAPI_CALL vkResetDescriptorPool(VkDevice device, VkDescriptorPool pool,
                                                   VkDescriptorPoolResetFlags flags) {
    (void)device; (void)pool; (void)flags; abort();
}
VKAPI_ATTR void VKAPI_CALL vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool pool,
                                                  const VkAllocationCallbacks *allocator) {
    (void)device; (void)pool; (void)allocator; abort();
}
void vk_texture_publication_release(TextureImagePublication *publication) { assert(!publication); }
'''
    fixture += '\n'.join((chunk_size, pending_type, owners, footprint)) + r'''
static PlatMutex st_lock = PLAT_MUTEX_INIT, res_lock = PLAT_MUTEX_INIT;
static PlatCond cv_work = PLAT_COND_INIT;
static uint64_t done;
static Pending *queue, *rqueue;
static int qhead, qn, qcap, rqhead, rqn;

typedef struct DrawCtx {
    CbRes *res;
    uint64_t res_fence, prep_incarnation;
    int B;
} DrawCtx;
static _Thread_local DrawCtx *dc;
static void prepared_stats_flush(DrawCtx *context) { assert(context == dc); }
''' + '\n'.join((pending, provider, callbacks)) + r'''

static unsigned reclaim_domain(unsigned domain, uint64_t bytes) {
    assert(reclaim && !lock_depth);
    RcAdmissionVector deficit = {{0}};
    deficit.amount[domain] = bytes;
    return reclaim(reclaim_context, &deficit);
}

static Native *backing(VkBuffer buffer) {
    for (unsigned i = 0; i < creates; i++)
        if (native[i].buffer == buffer) return &native[i];
    abort();
}

static unsigned live_on_heap(unsigned type) {
    unsigned count = 0;
    for (unsigned i = 0; i < creates; i++) count += native[i].live && native[i].type == type;
    return count;
}

static void set_context(void) {
    context.vma = (VmaAllocator)(uintptr_t)1;
    context.props.deviceType = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    context.mem_props.memoryHeapCount = context.mem_props.memoryTypeCount = 2;
    context.mem_props.memoryTypes[0] = (VkMemoryType){
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0,
    };
    context.mem_props.memoryTypes[1] = (VkMemoryType){
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1,
    };
    context.mem_props.memoryHeaps[1].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
}

static void advance(uint64_t completed, uint64_t handed, int idle) {
    assert(done <= completed && completed <= handed);
    done = completed;
    pending_dispose_remaining(completed, handed, idle);
}

int main(void) {
    enum { SPLIT_SCENE = 10, UNCERTAIN_SCENE, UNSENT_SCENE, LARGE_SCENE, FINAL_SCENE };
    set_context();
    DrawCtx main_ctx = {0}, worker_ctx = {0}, other_ctx = {0};
    VkExec main = {.dc = &main_ctx, .fence = SPLIT_SCENE};
    VkExec worker = {.dc = &worker_ctx, .fence = SPLIT_SCENE};
    VkExec other = {.dc = &other_ctx, .fence = SPLIT_SCENE};
    VkBuffer first, split, parallel, device_local;
    VkDeviceSize offset;

    uint8_t *first_map = scratch(&main, 1, &first, &offset);
    assert(!offset && first_map == backing(first)->map && creates == 1 && qn == 1);
    first_map[0] = 0x51;
    CbRes *scene_owner = main_ctx.res;
    dc = &main_ctx;
    vk_exec_draw_new_cb(); // The split changes the recording buffer, while the scene's reads continue.
    uint8_t *split_map = scratch(&main, 257, &split, &offset);
    assert(split == first && offset == 256 && split_map == first_map + 256);
    assert(main_ctx.res == scene_owner && main_ctx.res->chunks[0].used == 768 && creates == 1 && qn == 1);
    assert(first_map[0] == 0x51);
    split_map[0] = 0x62;

    assert(scratch(&worker, 256, &parallel, &offset) && !offset && parallel != first);
    assert(worker_ctx.res != scene_owner && worker_ctx.res->fence == SPLIT_SCENE);
    native_type = 1;
    assert(scratch(&other, 256, &device_local, &offset) && !offset && device_local != first && device_local != parallel);
    assert(creates == 3 && qn == 3 && !nspare_chunk);
    assert(reclaim_domain(RC_BUDGET_RAM, CHUNK_BYTES) == RC_BUDGET_RECLAIM_NONE);

    advance(SPLIT_SCENE - 1, SPLIT_SCENE, 0);
    Chunk unavailable = {0};
    assert(qn == 3 && !nspare_chunk && !progress_calls && !destroys);
    assert(!scratch_take_spare(CHUNK_BYTES, &unavailable));
    assert(first_map[0] == 0x51 && split_map[0] == 0x62);
    advance(SPLIT_SCENE, SPLIT_SCENE, 0);
    assert(!qn && nspare_chunk == 3 && progress_calls == 3 && !destroys);

    // Staging pressure cannot select draw chunks. Actual VMA padding lets one host chunk cover this deficit.
    assert(reclaim_domain(RC_BUDGET_STAGING, CHUNK_BYTES) == RC_BUDGET_RECLAIM_NONE);
    assert(reclaim_domain(RC_BUDGET_RAM, CHUNK_BYTES + NATIVE_PADDING) == RC_BUDGET_RECLAIM_DESTROYED);
    assert(nspare_chunk == 2 && live_on_heap(0) == 1 && live_on_heap(1) == 1 && destroys == 1);
    assert(reclaim_domain(RC_BUDGET_GPU_FIRST + 2, CHUNK_BYTES) == RC_BUDGET_RECLAIM_NONE);

    main.fence = UNCERTAIN_SCENE;
    worker.fence = UNSENT_SCENE;
    VkBuffer uncertain, unsent;
    uint8_t *uncertain_map = scratch(&main, 256, &uncertain, &offset);
    assert(uncertain_map && !offset && backing(uncertain)->live);
    uncertain_map[0] = 0x73;
    assert(scratch(&worker, 256, &unsent, &offset) && !offset && unsent != uncertain);
    assert(creates == 3 && qn == 2 && !nspare_chunk);

    // The shared disposal rule releases only the never-handed scene on undrained loss.
    advance(SPLIT_SCENE, UNCERTAIN_SCENE, 0);
    assert(qn == 1 && queue[qhead].fence == UNCERTAIN_SCENE && nspare_chunk == 1 && progress_calls == 4);
    unsigned unsent_heap = RC_BUDGET_GPU_FIRST + backing(unsent)->type;
    unsigned uncertain_heap = RC_BUDGET_GPU_FIRST + backing(uncertain)->type;
    assert(reclaim_domain(uncertain_heap, CHUNK_BYTES) == RC_BUDGET_RECLAIM_NONE);
    assert(reclaim_domain(unsent_heap, CHUNK_BYTES) == RC_BUDGET_RECLAIM_DESTROYED);
    assert(!backing(unsent)->live && backing(uncertain)->live && uncertain_map[0] == 0x73);
    assert(!scratch_take_spare(CHUNK_BYTES, &unavailable));

    // A drained device supplies physical proof even though the uncertain scene never signaled its final fence.
    advance(SPLIT_SCENE, UNCERTAIN_SCENE, 1);
    assert(!qn && nspare_chunk == 1 && progress_calls == 5);
    advance(SPLIT_SCENE, UNCERTAIN_SCENE, 1);
    assert(nspare_chunk == 1 && progress_calls == 5);

    other.fence = LARGE_SCENE;
    VkBuffer large;
    assert(scratch(&other, CHUNK_BYTES + 1, &large, &offset) && !offset && large != uncertain);
    assert(creates == 4 && other_ctx.res->chunks[0].size == CHUNK_BYTES + 256);
    assert(nspare_chunk == 1 && reclaim_domain(uncertain_heap, CHUNK_BYTES) == RC_BUDGET_RECLAIM_DESTROYED);
    assert(backing(large)->live && qn == 1 && !nspare_chunk);
    advance(LARGE_SCENE, LARGE_SCENE, 0);
    assert(!backing(large)->live && !qn && !nspare_chunk && destroys == creates);


    native_type = 0;
    main.fence = FINAL_SCENE;
    VkBuffer final;
    assert(scratch(&main, 32, &final, &offset) && !offset);
    advance(FINAL_SCENE, FINAL_SCENE, 0);
    assert(!qn && nspare_chunk == 1 && backing(final)->live);
    vk_exec_draw_scratch_shutdown();
    assert(!nspare_chunk && !backing(final)->live && destroys == creates);

    context_ready = 0;
    unsigned reads_at_stop = context_reads;
    assert(reclaim_domain(RC_BUDGET_RAM, CHUNK_BYTES) == RC_BUDGET_RECLAIM_NONE);
    vk_exec_draw_scratch_shutdown();
    assert(context_reads == reads_at_stop && destroys == creates && !lock_depth);
    free(queue);
    free(rqueue);
    puts("mapped draw scratch: aligned reuse, scene owners, completed reclaim and shutdown passed");
    return 0;
}
'''

    cc = os.environ.get('CC') or shutil.which('clang')
    if not cc:
        raise SystemExit('Clang is required (set CC)')
    toolchain = Path(shutil.which(cc) or cc).resolve()
    vma_include = Path(os.environ.get('VMA_INCLUDE', toolchain.parent.parent / 'include' / 'vma'))
    env = dict(os.environ, PATH=str(toolchain.parent) + os.pathsep + os.environ.get('PATH', ''))
    with tempfile.TemporaryDirectory(prefix='mapped-draw-scratch-') as directory:
        source = Path(directory) / 'check.c'
        executable = Path(directory) / ('check.exe' if os.name == 'nt' else 'check')
        source.write_text(fixture)
        subprocess.run([str(toolchain), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=undefined', '-fsanitize-trap=undefined',
                        '-I' + str(ROOT / 'runtime'), '-I' + str(vma_include), str(source), '-o', str(executable)],
                       env=env, check=True)
        return subprocess.run([str(executable)], env=env).returncode


if __name__ == '__main__':
    raise SystemExit(main())
