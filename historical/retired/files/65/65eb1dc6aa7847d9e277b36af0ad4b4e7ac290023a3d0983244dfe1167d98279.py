"""Exercise the native mesh marker's combined VMA and host admission."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / "runtime"
VMA_FIXTURE = Path(__file__).with_name("resource_core_vma_check.c")


PREP_STUBS = r"""
volatile int32_t vk_lost;
struct VkMemSpanCapture { unsigned refs; };
typedef struct { unsigned saved[16]; } NativeRmwTail;
typedef struct {
    VkBuffer mirror;
    RcRegistryBufferSpan native;
} SelectedMirrorWord;
struct VkMemNativeRmwWord {
    SelectedMirrorWord source;
    VkMemSpan descriptor;
    RcBudgetTicket host;
    VkBuffer marker;
    VmaAllocation allocation;
    volatile uint32_t *mapped;
    VkMemSpanCapture *provider;
    RcRegistryPosition output;
    uint64_t marker_generation;
    unsigned references;
    NativeRmwTail *workspace;
};
enum { RMW_WORD_LIMIT = 16 };
static struct { unsigned word_count; VkMemNativeRmwWord *scene; uint64_t generation; } RW;
static unsigned host_cancels, flushes;
static int marker_mapped;
static VkResult flush_status;
static uint32_t marker_words[2];

int vk_sync_stopping(void) { return 0; }
RcRegistry *rc_registry_runtime(void) { return NULL; }
RcRegistryResult rc_registry_buffer_access_check(RcRegistry *registry, RcRegistryBufferSpan span,
                                                 RcRegistryPosition position) {
    assert(!registry && span.native.offset == 4 && position.scene == 7 && position.ordinal == 2);
    return RC_REGISTRY_OK;
}
VkMemSpanCapture *vk_mem_span_capture_retain(VkMemSpanCapture *capture) { capture->refs++; return capture; }
void vk_mem_span_capture_release(VkMemSpanCapture **capture) { (*capture)->refs--; *capture = NULL; }

static RcRegistryResult selected_mirror_word(VkMemSpanCapture *provider, const VkMemSpan *descriptor,
    uint64_t address, uint64_t size, RcRegistryPosition read, SelectedMirrorWord *out) {
    assert(provider->refs == 1 && descriptor->pool && address == 0x1004 && size == 64 && read.scene == 7);
    *out = (SelectedMirrorWord){.mirror = (VkBuffer)(uintptr_t)9, .native.native.offset = 4};
    return RC_REGISTRY_OK;
}
static int native_rmw_pipeline_ready(VkCtx *c) { return c == &context; }
static int native_rmw_tail_supported(const void *pool, uint64_t offset) { return pool && offset == 4; }
int mem_lazy_range_unborrowed(uint64_t address, uint64_t bytes, uint64_t mirror, uint64_t offset) {
    return address == 0x1004 && bytes == 4 && mirror == 9 && offset == 4;
}
static int cfg_bool(const char *name) { (void)name; return 0; }
void rt_log(const char *format, ...) { (void)format; assert(0); }
VkResult vmaFlushAllocation(VmaAllocator allocator, VmaAllocation allocation, VkDeviceSize offset, VkDeviceSize size) {
    assert(allocator == context.vma && allocation && !offset && size == sizeof marker_words);
    assert(!marker_words[0] && !marker_words[1]);
    flushes++;
    return flush_status;
}

static VkResult mesh_test_allocate_mapped(VkCtx *c, size_t host_bytes, VkDeviceSize marker_bytes, RcBudgetTicket *host,
    RcVmaDependency *dependency, VkBuffer *marker, VmaAllocation *allocation, VmaAllocationInfo *info) {
    assert(marker_bytes == 2 * sizeof(uint32_t));
    VkResult result = native_rmw_marker_allocate(c, host_bytes, marker_bytes, host, dependency, marker, allocation, info);
    if (result == VK_SUCCESS && marker_mapped) info->pMappedData = marker_words;
    return result;
}
static RcAdmissionStatus mesh_test_cancel_host(RcBudgetTicket *host) {
    assert(host->token.ledger);
    host_cancels++;
    return resource_core_budget_cancel(host);
}
#define native_rmw_marker_allocate mesh_test_allocate_mapped
#define resource_core_budget_cancel mesh_test_cancel_host
"""


CASES = r"""
static void release_mesh(VkBuffer marker, VmaAllocation allocation, RcBudgetTicket *host, uint64_t host_bytes) {
    RcBudgetSnapshot usage;
    resource_core_budget_snapshot(&usage);
    assert(usage.reserved.amount[RC_BUDGET_RAM] == host_bytes);
    assert(usage.reserved.amount[RC_BUDGET_COMMIT] == host_bytes);
    const RcAdmissionVector retained = {.amount = {
        [RC_BUDGET_RAM] = host_bytes, [RC_BUDGET_COMMIT] = host_bytes}};
    assert(resource_core_budget_materialize(host, &retained) == RC_ADMISSION_OK);
    resource_core_vma_destroy_buffer(context.vma, marker, allocation);
    assert(resource_core_budget_retire(host) == RC_ADMISSION_OK);
    assert(resource_core_budget_destroyed(host) == RC_ADMISSION_OK);
    resource_core_budget_snapshot(&usage);
    for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; ++d) {
        assert(!usage.reserved.amount[d]);
        assert(!usage.producer[RC_BUDGET_BUFFER].retained.amount[d]);
        assert(!usage.producer[RC_BUDGET_BUFFER].pending.amount[d]);
    }
}

static void rejected_old_request(void) {
    start(256);
    RcBudgetTicket host = {0};
    RcVmaDependency dep = {0};
    const RcVmaRequest invalid = {.producer = RC_BUDGET_BUFFER, .required = 1,
        .dependency = &dep, .host_bytes = MB, .host_ticket = &host};
    const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 8};
    const VmaAllocationCreateInfo placement = {0};
    VkBuffer marker;
    VmaAllocation allocation;
    RcAdmissionStatus why;
    assert(resource_core_vma_create_buffer(&invalid, context.vma, &info, &placement, &marker,
        &allocation, NULL, &why) == VK_ERROR_INITIALIZATION_FAILED);
    assert(!marker && !allocation && !host.token.ledger && !dep.selected && !native.reuse_calls && !native.new_calls);
    assert(why == RC_ADMISSION_INVALID);
}

static void successful_marker(int reuse) {
    start(256);
    native.type = 1;
    native.reuse = reuse;
    RcBudgetTicket host = {0};
    RcVmaDependency dep = {0};
    VkBuffer marker = VK_NULL_HANDLE;
    VmaAllocation allocation = NULL;
    uint64_t bytes = MB;
    test_reuse_commit = reuse ? 17 : 0;
    assert(native_rmw_marker_allocate(&context, bytes, 2 * sizeof(uint32_t), &host, &dep, &marker, &allocation, NULL) == VK_SUCCESS);
    assert(marker && allocation && host.token.ledger && dep.selected && dep.memory_type == 1);
    assert(dep.reuse.amount[RC_BUDGET_RAM] == native.need + bytes);
    assert(dep.reuse.amount[RC_BUDGET_COMMIT] == bytes + test_reuse_commit);
    assert(dep.peak.amount[RC_BUDGET_COMMIT] == native.expected_growth + bytes);
    assert(native.reuse_calls == 1 && native.new_calls == (unsigned)!reuse);
    release_mesh(marker, allocation, &host, bytes);
    assert(native.destroys == 1 && !host.token.ledger);
    test_reuse_commit = 0;
}

static void refusal_and_retry(void) {
    start(256);
    native.type = 1;
    native.reuse = 1;
    RcBudgetTicket host = {0};
    RcVmaDependency dep = {0};
    VkBuffer marker = VK_NULL_HANDLE;
    VmaAllocation allocation = NULL;
    RcBudgetReadiness before;
    resource_core_budget_readiness(1, &before);
    uint64_t bytes = before.available.amount[RC_BUDGET_COMMIT] + 1;
    assert(native_rmw_marker_allocate(&context, bytes, 2 * sizeof(uint32_t), &host, &dep, &marker, &allocation, NULL) == VK_NOT_READY);
    assert(!marker && !allocation && !host.token.ledger && !native.new_calls);
    assert(dep.selected && dep.peak.amount[RC_BUDGET_COMMIT] == bytes);
    assert(dep.peak.amount[RC_BUDGET_RAM] == native.need + bytes);
    assert(native.reuse_calls == 1 && native.destroys == 1);
    assert(!resource_core_vma_dependency_ready(&dep, &before));
    sample.free.amount[RC_BUDGET_COMMIT] += 1024 * MB;
    sample.free.amount[RC_BUDGET_RAM] += 1024 * MB;
    clock_ns += 1000000000;
    resource_core_budget_refresh();
    RcBudgetReadiness after;
    resource_core_budget_readiness(1, &after);
    assert(resource_core_vma_dependency_ready(&dep, &after));
    assert(native_rmw_marker_allocate(&context, bytes, 2 * sizeof(uint32_t), &host, &dep, &marker, &allocation, NULL) == VK_SUCCESS);
    release_mesh(marker, allocation, &host, bytes);
    assert(native.reuse_calls == 2 && native.destroys == 2 && !host.token.ledger);
}

static void failed_marker(int overflow) {
    start(256);
    native.type = 1;
    native.fail = !overflow;
    test_reuse_commit = overflow ? UINT64_MAX : 0;
    RcBudgetTicket host = {0};
    RcVmaDependency dep = {0};
    VkBuffer marker = VK_NULL_HANDLE;
    VmaAllocation allocation = NULL;
    VkResult expected = overflow ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(native_rmw_marker_allocate(&context, MB, 2 * sizeof(uint32_t), &host, &dep, &marker, &allocation, NULL) == expected);
    assert(!marker && !allocation && !host.token.ledger);
    assert(native.new_calls == (unsigned)!overflow && native.reuse_calls == (unsigned)!overflow);
    RcBudgetSnapshot usage;
    resource_core_budget_snapshot(&usage);
    assert(!usage.reserved.amount[RC_BUDGET_RAM] && !usage.reserved.amount[RC_BUDGET_COMMIT]);
    assert(!usage.producer[RC_BUDGET_BUFFER].retained.amount[RC_BUDGET_COMMIT]);
    test_reuse_commit = 0;
}

static void prepare_mapping(int which) {
    start(256);
    native.type = 1;
    native.reuse = 1;
    host_cancels = flushes = 0;
    marker_mapped = which != 0;
    marker_words[0] = marker_words[1] = 19;
    flush_status = which == 1 ? VK_ERROR_MEMORY_MAP_FAILED : VK_SUCCESS;
    VkMemSpanCapture capture = {.refs = 1};
    VkMemSpan descriptor = {.pool = &capture};
    RcVmaDependency dep = {0};
    VkMemNativeRmwWord *word = NULL;
    VkResult result = vk_mem_native_rmw_word_prepare(&capture, &descriptor, 64, 0x1004,
        (RcRegistryPosition){7, 2}, &dep, &word);
    assert(flushes == (unsigned)marker_mapped);
    if (which == 2) {
        assert(result == VK_SUCCESS && word && word->references == 1 && word->workspace && capture.refs == 2);
        assert(!host_cancels && !native.destroys);
        native_rmw_word_destroy(word);
    } else {
        assert(result == (which ? VK_ERROR_MEMORY_MAP_FAILED : VK_ERROR_OUT_OF_HOST_MEMORY));
        assert(!word && host_cancels == 1);
    }
    assert(native.destroys == 1 && capture.refs == 1);
    RcBudgetSnapshot usage;
    resource_core_budget_snapshot(&usage);
    for (unsigned d = 0; d < RC_ADMISSION_MAX_DOMAINS; ++d) {
        assert(!usage.reserved.amount[d]);
        assert(!usage.producer[RC_BUDGET_BUFFER].retained.amount[d]);
        assert(!usage.producer[RC_BUDGET_BUFFER].pending.amount[d]);
    }
}

int main(void) {
    rejected_old_request();
    successful_marker(0);
    successful_marker(1);
    refusal_and_retry();
    failed_marker(0);
    failed_marker(1);
    for (int i = 0; i < 3; ++i) prepare_mapping(i);
    puts("native mesh admission: old request rejected; growth, reuse, retry, driver rollback, overflow, and map/flush lifetime passed");
    return 0;
}
"""


def main():
    compiler = os.environ.get("CC") or shutil.which("clang")
    if not compiler:
        raise SystemExit("Clang is required (set CC)")
    cc = Path(shutil.which(compiler) or compiler).resolve()
    include = Path(os.environ.get("VMA_INCLUDE", cc.parent.parent / "include/vma"))
    memory = (RUNTIME / "vk_memory.c").read_text(encoding="utf-8")
    start = memory.index("static VkResult native_rmw_marker_allocate(")
    end = memory.index("VkResult vk_mem_native_rmw_word_prepare(", start)
    allocation = memory[start:end]
    prepare = memory[end:memory.index("int vk_mem_native_rmw_word_current(", end)]
    destroy_start = memory.index("static void native_rmw_word_destroy(")
    destroy = memory[destroy_start:memory.index("static void native_rmw_word_release(", destroy_start)]
    # The real VMA reuse query normally has no commit growth. Exercise checked addition even if a query
    # reports an existing commit component, while keeping the real query and allocation paths underneath.
    prefix = f'''
#define main shared_vma_fixture_main
#include "{VMA_FIXTURE.as_posix()}"
#undef main

static uint64_t test_reuse_commit;
static VkResult mesh_test_peak(const RcVmaRequest *request, const VkBufferCreateInfo *buffer,
    const VmaAllocationCreateInfo *requested, VmaAllocationCreateInfo *chosen, RcAdmissionVector *peak) {{
    VkResult result = resource_core_vma_buffer_peak(request, buffer, requested, chosen, peak);
    if (result == VK_SUCCESS && request->dependency)
        request->dependency->reuse.amount[RC_BUDGET_COMMIT] = test_reuse_commit;
    return result;
}}
#define resource_core_vma_buffer_peak mesh_test_peak
'''
    env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
    with tempfile.TemporaryDirectory(prefix="native-mesh-admission-") as temporary:
        source = Path(temporary) / "check.c"
        exe = source.with_suffix(".exe" if os.name == "nt" else "")
        source.write_text(prefix + allocation + "\n#undef resource_core_vma_buffer_peak\n" + PREP_STUBS + prepare +
                          "\n#undef native_rmw_marker_allocate\n#undef resource_core_budget_cancel\n" + destroy + CASES,
                          encoding="utf-8")
        subprocess.run([str(cc), "-std=c11", "-O1", "-fsanitize=undefined", "-fsanitize-trap=undefined",
                        f"-I{include}", str(source), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
