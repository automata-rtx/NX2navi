
#include <assert.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct { int selected, type, peak; } RcVmaDependency;
typedef struct { int required, ready; } RcBudgetReadiness;
typedef struct { int unused; } RcBudgetProgress;
typedef int VkResult;
enum { VK_SUCCESS, VK_NOT_READY, VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_OUT_OF_HOST_MEMORY,
       VK_ERROR_FORMAT_NOT_SUPPORTED, VK_ERROR_DEVICE_LOST };
typedef struct { RcVmaDependency dependency; VkResult result; int required; } VkConversionRefusal;
typedef struct { uint64_t fence, upload; } VkConversionPrior;
typedef struct { unsigned uses; } NativeHold;
typedef struct { int alloc; uint64_t tl, seq; NativeHold *native; } Dead;
typedef struct { int one_use, alloc; } Staging;
typedef struct { uint64_t seq; int nstg; Staging *stg; } Batch;
static Dead dead[4];
static Batch inflight[2];
static int ndead, ninflight, cmd_once, cmd_lock, lost, wait_release, ready, collected, waits, services, givebacks;
static uint64_t submitted_seq, done_seq, handed_fence, fence_done, clock_ns;
static struct { int depth; } tex_lock = {1};
static jmp_buf terminal;
static const char *reason;
static int n_retries, n_failures;
typedef struct { struct { uint64_t scene, ordinal; } position; } VkCpuSampleRead;
static void cmd_init(void *p) { (void)p; }
static void plat_once(int *p, void (*init)(void *), void *data) { if (!*p) { *p = 1; init(data); } }
static void plat_rmutex_lock(int *p) { assert(!tex_lock.depth && !*p); *p = 1; }
static void plat_rmutex_unlock(int *p) { assert(*p == 1); *p = 0; }
static uint64_t vk_sync_fence_done(void) { return fence_done; }
static uint64_t vk_sync_handed_final_fence(void) { return handed_fence; }
static int resource_core_vma_dependency_retirement(const RcVmaDependency *d, int allocation) {
    assert(cmd_lock); return d->type == allocation;
}
static int resource_core_vma_dependency_candidate(const RcVmaDependency *d, int allocation) {
    return resource_core_vma_dependency_retirement(d, allocation);
}
static void resource_core_budget_readiness(int required, RcBudgetReadiness *now) {
    assert(!tex_lock.depth); *now = (RcBudgetReadiness){required, ready};
}
static int resource_core_vma_dependency_ready(const RcVmaDependency *dep, const RcBudgetReadiness *now) {
    return dep->selected && now->required && now->ready;
}
static void resource_core_vma_dependency_rebase(RcVmaDependency *dep, int required) {
    assert(tex_lock.depth == 1 && dep->selected && required); ready = 0;
}
static void resource_core_budget_wait(unsigned ms) {
    assert(!tex_lock.depth && !cmd_lock && ms == 5); waits++; clock_ns += 500000000;
}
static void resource_core_budget_refresh(void) { assert(!tex_lock.depth && !cmd_lock); }
static void resource_core_budget_service(int required, int *peak, RcBudgetProgress *out) {
    assert(!tex_lock.depth && !cmd_lock && required && *peak); out->unused = 0; services++;
}
static void vk_mem_collect(void) {
    assert(!tex_lock.depth && !cmd_lock); collected++;
    if (wait_release && waits == wait_release) { ready = 1; done_seq = submitted_seq; fence_done = handed_fence; }
}
static void vk_mem_give_back(void) { assert(!tex_lock.depth && !cmd_lock); givebacks++; }
static int vk_device_is_lost(void) { return lost; }
static void vk_device_lost_check(VkResult result, const char *where) { assert(result == VK_ERROR_DEVICE_LOST && where); lost = 1; }
static uint64_t vk_exec_recording_fence(void) { assert(tex_lock.depth == 1); return 10; }
static uint64_t kern_now_ns(void) { return clock_ns; }
static void unlock(void) { assert(tex_lock.depth == 1); tex_lock.depth = 0; }
static void lock(void) { assert(!tex_lock.depth && !cmd_lock); tex_lock.depth = 1; }
static void cpu_sample_conversion_event(const VkCpuSampleRead *read, const char *state) {
    assert(read->position.scene == 7 && read->position.ordinal == 18 && tex_lock.depth == 1);
    if (!strcmp(state, "conversion-retry")) n_retries++;
    else if (!strcmp(state, "conversion-failed")) n_failures++;
    else assert(0);
}
static _Noreturn void rt_fatal(const char *format, ...) {
    va_list args;
    assert(tex_lock.depth == 1 && strstr(format, "required converted texture preparation"));
    va_start(args, format);
    assert(va_arg(args, unsigned long long) == 7);
    assert(va_arg(args, unsigned long long) == 18);
    reason = va_arg(args, const char *);
    va_end(args);
    longjmp(terminal, 1);
}
VkConversionPrior vk_conversion_prior(const RcVmaDependency *dependency, uint64_t original_fence) {
    VkConversionPrior prior = {0};
    if (!dependency->selected || !original_fence) return prior;
    plat_once(&cmd_once, cmd_init, NULL);
    plat_rmutex_lock(&cmd_lock);
    uint64_t fence_done = vk_sync_fence_done();
    uint64_t handed = vk_sync_handed_final_fence();
    for (int i = 0; i < ndead; i++) {
        const Dead *d = &dead[i];
        if (!d->alloc || d->tl >= original_fence || d->tl > handed || d->seq > submitted_seq ||
            (d->tl <= fence_done && d->seq <= done_seq)) continue;
        if (d->native && d->native->uses) continue;
        if (!resource_core_vma_dependency_retirement(dependency, d->alloc)) continue;
        prior.fence = d->tl > fence_done ? d->tl : 0;
        prior.upload = d->seq > done_seq ? d->seq : 0;
        break;
    }
    // One-use conversion staging is destroyed on its own handed upload's completion.
    for (int i = 0; !prior.fence && !prior.upload && i < ninflight; i++) {
        const Batch *batch = &inflight[i];
        for (int j = 0; j < batch->nstg; j++) {
            const Staging *staging = &batch->stg[j];
            if (!staging->one_use || !resource_core_vma_dependency_candidate(dependency, staging->alloc)) continue;
            prior.upload = batch->seq;
            break;
        }
    }
    plat_rmutex_unlock(&cmd_lock);
    return prior;
}
typedef struct { unsigned route; uint64_t deadline; } ConversionRecovery;

static void cpu_sample_conversion_failed(const VkCpuSampleRead *read, VkResult result, const char *cause) {
    cpu_sample_conversion_event(read, "conversion-failed");
    rt_fatal("vk: required converted texture preparation at scene %llu ordinal %llu: %s (result %d)",
             (unsigned long long)read->position.scene, (unsigned long long)read->position.ordinal, cause, (int)result);
}

static int cpu_sample_conversion_ready(const VkConversionRefusal *refusal) {
    RcBudgetReadiness now;
    resource_core_budget_readiness(refusal->required, &now);
    return resource_core_vma_dependency_ready(&refusal->dependency, &now);
}

static int cpu_sample_conversion_wait(const VkCpuSampleRead *read, VkConversionRefusal *refusal,
                                      ConversionRecovery *recovery) {
    VkResult result = refusal->result;
    if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "converted texture preparation");
    if (vk_device_is_lost()) return 0;
    if (result != VK_NOT_READY && result != VK_ERROR_OUT_OF_DEVICE_MEMORY && result != VK_ERROR_OUT_OF_HOST_MEMORY)
        cpu_sample_conversion_failed(read, result, "unsupported preparation");

    // Exact private preparation has one initial attempt and one required allocator give-back retry.
    // Exclude the disposable staging destroyed by our own failed attempt from observed external progress.
    unsigned route = recovery->route;
    if (route < 2) recovery->route++;
    else if (refusal->dependency.selected)
        resource_core_vma_dependency_rebase(&refusal->dependency, refusal->required);
    uint64_t original_fence = vk_exec_recording_fence();
    assert(tex_lock.depth == 1);
    unlock();
    // Collect handed work only. The current draw and open upload prefix belong to their recorders.
    vk_mem_collect();
    if (route == 1) {
        vk_mem_give_back();
        if (refusal->dependency.selected) {
            RcBudgetProgress progress;
            resource_core_budget_service(refusal->required, &refusal->dependency.peak, &progress);
        }
    }
    int ready = route < 2;
    if (!ready && refusal->dependency.selected) {
        // A bounded wait can observe earlier compatible retirement. A timer or unrelated fence is not readiness.
        if (!recovery->deadline) recovery->deadline = kern_now_ns() + 2000000000ull;
        while (!vk_device_is_lost()) {
            resource_core_budget_refresh();
            if (kern_now_ns() >= recovery->deadline) break;
            if ((ready = cpu_sample_conversion_ready(refusal))) break;
            VkConversionPrior prior = vk_conversion_prior(&refusal->dependency, original_fence);
            if (!prior.fence && !prior.upload) {
                // Retirement may have completed between the preceding collection and the ownership check.
                vk_mem_collect();
                resource_core_budget_refresh();
                ready = cpu_sample_conversion_ready(refusal);
                break;
            }
            resource_core_budget_wait(5);
            vk_mem_collect();
        }
    }
    lock();
    if (vk_device_is_lost()) return 0;
    if (!ready) cpu_sample_conversion_failed(read, result, "no compatible earlier capacity");
    cpu_sample_conversion_event(read, "conversion-retry");
    return 1;
}

static const VkCpuSampleRead read = {{7, 18}};
static VkConversionRefusal refuse = {{1, 2, 1}, VK_NOT_READY, 1};
static ConversionRecovery routes;

static void stop(const char *expected, int n_waits) {
    int retries_before = n_retries;
    if (setjmp(terminal) == 0) {
        cpu_sample_conversion_wait(&read, &refuse, &routes);
        assert(0 && "fatal disposition missing");
    }
    assert(!strcmp(reason, expected) && waits == n_waits && retries_before == n_retries);
    assert(tex_lock.depth == 1 && !cmd_lock);
}

int main(void) {
    const RcVmaDependency *dep = &refuse.dependency;
    assert(!cpu_sample_conversion_wait(&read, &(VkConversionRefusal){.result = VK_ERROR_DEVICE_LOST}, &routes));
    lost = 0;

    submitted_seq = 8; done_seq = 7; handed_fence = 9; fence_done = 8;
    NativeHold native = {1};
    dead[0] = (Dead){2, 10, 8, NULL}; // This original scene cannot satisfy itself.
    dead[1] = (Dead){2, 0, 9, NULL};  // This upload was never handed.
    dead[2] = (Dead){2, 9, 8, &native}; // Earlier, but still physically held.
    dead[3] = (Dead){3, 9, 8, NULL}; // A different allocation kind cannot satisfy this request.
    ndead = 4;
    unlock();
    VkConversionPrior prior = vk_conversion_prior(dep, 10);
    assert(!prior.fence && !prior.upload);
    native.uses = 0;
    handed_fence = 8;
    prior = vk_conversion_prior(dep, 10);
    assert(!prior.fence && !prior.upload); // An earlier scene may still be software-batched.
    handed_fence = 9;
    prior = vk_conversion_prior(dep, 10);
    assert(prior.fence == 9 && prior.upload == 8);
    native.uses = 1;
    Staging staging = {1, 2};
    inflight[0] = (Batch){8, 1, &staging}; ninflight = 1;
    prior = vk_conversion_prior(dep, 10);
    assert(!prior.fence && prior.upload == 8);
    ninflight = 0;
    lock();

    assert(cpu_sample_conversion_wait(&read, &refuse, &routes));
    assert(cpu_sample_conversion_wait(&read, &refuse, &routes));
    assert(n_retries == 2 && givebacks == 1 && services == 1 && waits == 0);
    stop("no compatible earlier capacity", 0);
    refuse.dependency.selected = 0;
    stop("no compatible earlier capacity", 0);
    refuse.dependency.selected = 1;
    refuse.result = VK_ERROR_FORMAT_NOT_SUPPORTED;
    stop("unsupported preparation", 0);
    refuse.result = VK_NOT_READY;

    native.uses = 0;
    wait_release = 1;
    assert(cpu_sample_conversion_wait(&read, &refuse, &routes));
    assert(n_retries == 3 && waits == 1 && ready);

    wait_release = 0;
    done_seq = 7; fence_done = 8; clock_ns = 0; routes.deadline = 0;
    stop("no compatible earlier capacity", 5);
    assert(n_failures == 4 && collected > waits);
    puts("Converted preparation checked current/unhanded/held dependencies, actual earlier completion, bounded no progress, permanent refusal and device loss");
}
