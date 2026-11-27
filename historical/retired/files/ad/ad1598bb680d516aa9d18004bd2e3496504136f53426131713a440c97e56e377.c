#include "vk_gpa.h"
#include "vk_concrete_budget.h"
#include "resource_core_vma.h"
#include "platform/platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "GPA test failed at %d: %s\n", __LINE__, #condition); abort(); \
} } while (0)
typedef struct {
    size_t bytes;
    uint32_t *data;
} Allocation;
typedef struct {
    unsigned refs, mirror_refs;
} Provider;
static VkCtx ctx = {.has_buffer_device_address = 1};
static struct { void (*fn)(void *); void *arg; } completion[64];
static unsigned npending, live_allocs, projected_tables, flushed_tables, completed, canceled;
static uint32_t last_uncertain;
static uint64_t next_writer;
static unsigned optional_host_charges, live_host_charges;

VkCtx *vk_ctx(void) { return &ctx; }
const char *cfg_get(const char *name) { (void)name; return NULL; }
void rt_fatal(const char *fmt, ...) { fprintf(stderr, "unexpected fatal: %s\n", fmt); abort(); }
void rt_log(const char *fmt, ...) { (void)fmt; }
void perf_size(PerfSizes *s, const char *n, uint64_t c, uint64_t l, uint64_t b) {
    (void)s; (void)n; (void)c; (void)l; (void)b;
}
void plat_mutex_lock(PlatMutex *m) { (void)m; }
void plat_mutex_unlock(PlatMutex *m) { (void)m; }
uint64_t plat_now_ns(void) { static unsigned now; return ++now; }
uint64_t vk_sync_issued(void) { return 1; }
void vk_completion_add(uint64_t fence, void (*fn)(void *), void *arg) {
    CHECK(fence == 2 && npending < sizeof completion / sizeof completion[0]);
    completion[npending++] = (typeof(completion[0])){fn, arg};
}
static void complete_callbacks(void) {
    for (unsigned i = 0; i < npending; ++i) completion[i].fn(completion[i].arg);
    npending = 0;
}

RcRegistry *rc_registry_runtime(void) { return (RcRegistry *)(uintptr_t)1; }
RcRegistryResult rc_registry_write_begin(RcRegistry *r, RcSourceRange x, RcRegistryWriterKind k, RcRegistryWrite *out) {
    CHECK(r && x.size && k == RC_REGISTRY_BUFFER);
    *out = (RcRegistryWrite){++next_writer, 0};
    return RC_REGISTRY_OK;
}
RcRegistryResult rc_registry_write_begin_at(RcRegistry *r, RcSourceRange x, RcRegistryWriterKind k,
                                            RcRegistryPosition at, RcRegistryWrite *out) {
    CHECK(at.scene && (at.ordinal & 1));
    return rc_registry_write_begin(r, x, k, out);
}
RcRegistryResult rc_registry_write_submit(RcRegistry *r, RcRegistryWrite w, uint64_t fence) {
    CHECK(r && w.id && fence);
    return RC_REGISTRY_OK;
}
RcRegistryResult rc_registry_write_complete_ranges(RcRegistry *r, RcRegistryWrite w, const RcSourceRange *x, uint32_t n) {
    CHECK(r && w.id && (!n || x));
    completed++;
    last_uncertain = n;
    return RC_REGISTRY_OK;
}
RcRegistryResult rc_registry_write_complete(RcRegistry *r, RcRegistryWrite w, int visible) {
    (void)r; (void)w; (void)visible;
    abort();
}
RcRegistryResult rc_registry_write_abandon(RcRegistry *r, RcRegistryWrite w, int executed) {
    CHECK(r && w.id && !executed);
    canceled++;
    return RC_REGISTRY_OK;
}

RcAdmissionStatus resource_core_budget_reserve(RcBudgetProducer p, int required, const RcAdmissionVector *v,
                                               RcBudgetTicket *out) {
    CHECK(p == RC_BUDGET_BUFFER && v);
    optional_host_charges += !required;
    live_host_charges++;
    out->token.ledger = (void *)(uintptr_t)1;
    return RC_ADMISSION_OK;
}
RcAdmissionStatus resource_core_budget_materialize(RcBudgetTicket *t, const RcAdmissionVector *v) {
    CHECK(t->token.ledger && v); return RC_ADMISSION_OK;
}
RcAdmissionStatus resource_core_budget_retire(RcBudgetTicket *t) {
    CHECK(t->token.ledger); return RC_ADMISSION_OK;
}
RcAdmissionStatus resource_core_budget_destroyed(RcBudgetTicket *t) {
    CHECK(t->token.ledger && live_host_charges); live_host_charges--; return RC_ADMISSION_OK;
}
RcAdmissionStatus resource_core_budget_cancel(RcBudgetTicket *t) {
    CHECK(t->token.ledger); return RC_ADMISSION_OK;
}
VkResult resource_core_vma_create_buffer(const RcVmaRequest *q, VmaAllocator a, const VkBufferCreateInfo *b,
    const VmaAllocationCreateInfo *p, VkBuffer *v, VmaAllocation *allocation, VmaAllocationInfo *i, RcAdmissionStatus *r) {
    (void)a; (void)r;
    CHECK(q && p && b->size);
    Allocation *owner = calloc(1, sizeof *owner);
    CHECK(owner);
    owner->bytes = b->size;
    owner->data = calloc(1, owner->bytes);
    CHECK(owner->data);
    *v = (VkBuffer)owner;
    *allocation = (VmaAllocation)owner;
    if (i) *i = (VmaAllocationInfo){.pMappedData = owner->data, .size = b->size};
    live_allocs++;
    if (!q->required) projected_tables++;
    return VK_SUCCESS;
}
void resource_core_vma_destroy_buffer(VmaAllocator a, VkBuffer b, VmaAllocation allocation) {
    (void)a;
    Allocation *owner = (Allocation *)allocation;
    CHECK((void *)b == owner && live_allocs);
    free(owner->data);
    free(owner);
    live_allocs--;
}
VKAPI_ATTR VkResult VKAPI_CALL vmaFlushAllocation(VmaAllocator a, VmaAllocation allocation,
                                                VkDeviceSize offset, VkDeviceSize bytes) {
    (void)a;
    Allocation *owner = (Allocation *)allocation;
    CHECK(bytes && offset <= owner->bytes && bytes <= owner->bytes - offset);
    flushed_tables++;
    return VK_SUCCESS;
}
VKAPI_ATTR VkDeviceAddress VKAPI_CALL vkGetBufferDeviceAddress(VkDevice d, const VkBufferDeviceAddressInfo *q) {
    (void)d;
    return (VkDeviceAddress)(uintptr_t)q->buffer;
}
void vk_concrete_budget_note(VkConcreteBudgetRole role, VkConcreteBudgetPhase phase, uint64_t bytes) {
    CHECK(role < BUDGET_CONCRETE_COUNT && phase <= BUDGET_PENDING && bytes);
}
uint64_t vk_concrete_budget_size(VmaAllocation allocation) { return ((Allocation *)allocation)->bytes; }
void vk_concrete_budget_buffer_destroy(VkConcreteBudgetRole role, VmaAllocator a, VkBuffer b, VmaAllocation allocation) {
    CHECK(role < BUDGET_CONCRETE_COUNT);
    resource_core_vma_destroy_buffer(a, b, allocation);
}
void vk_regular_device_owner_retain(void *p, VkRegularBufferStorage k) {
    Provider *owner = p;
    owner->refs++;
    if (k == REGULAR_STORAGE_NATIVE_MIRROR) owner->mirror_refs++;
}
void vk_regular_device_owner_release(void *p, VkRegularBufferStorage k) {
    Provider *owner = p;
    CHECK(owner->refs);
    owner->refs--;
    if (k == REGULAR_STORAGE_NATIVE_MIRROR) { CHECK(owner->mirror_refs); owner->mirror_refs--; }
}

static uint64_t pair(const uint32_t *p) { return p[0] | (uint64_t)p[1] << 32; }
static uint64_t address(VkDescriptorBufferInfo desc, uint64_t gva, unsigned twin) {
    CHECK(desc.buffer);
    const uint32_t *table = ((Allocation *)(uintptr_t)desc.buffer)->data;
    const uint32_t block = table[16 + (gva >> 24)];
    const uint32_t rec = table[16 + 65536 + block * 4096 + ((gva >> 12) & 4095)];
    return rec ? pair(table + table[2] + 4 * rec + 2 * twin) + gva : 0;
}
static VkGpaBinding *capture(VkGpaWriteScope *scope, uint64_t ordinal,
                            VkDescriptorBufferInfo *desc, uint64_t *generation) {
    return vk_gpa_bind_locked(scope, (RcRegistryPosition){1, ordinal}, desc, generation);
}

int main(void) {
    const uint64_t gva = 0x8000400000, page = 4096;
    const VkGpaEffectRange write = {gva + 20, 4};
    const VkBuffer physical_a = (VkBuffer)(uintptr_t)0x10110000, physical_b = (VkBuffer)(uintptr_t)0x20220000;
    Provider a = {0}, b = {0};
    uint32_t old = vk_gpa_map(gva, gva + page, physical_a, gva, 1, (VkGpaSourceOwner){&a, REGULAR_STORAGE_NATIVE_POOL, (VkDeviceMemory)(uintptr_t)0x1230, 4096, page, 0});
    CHECK(old);
    VkGpaWriteScope *earlier = vk_gpa_write_begin_at(&write, 1, 1, (RcRegistryPosition){1, 3});
    VkDescriptorBufferInfo old_desc, hole_desc, new_desc, mirror_desc;
    uint64_t old_generation, hole_generation, new_generation, mirror_generation;
    CHECK(!capture(earlier, 4, &old_desc, &old_generation));
    VkGpaBinding *earlier_bank = capture(earlier, 2, &old_desc, &old_generation);
    CHECK(earlier_bank && a.refs == 1 && address(old_desc, gva + 20, 0) == (uintptr_t)physical_a + 20);
    vk_gpa_binding_retain(earlier_bank);
    vk_gpa_binding_confirm(earlier, earlier_bank);
    const VkGpaNativeFootprint *old_proof = vk_gpa_write_footprint(earlier);
    CHECK(vk_gpa_footprint_count(old_proof) == 1);
    CHECK(vk_gpa_footprint_query(old_proof, (VkDeviceMemory)(uintptr_t)0x1230, 4096+20, 4, 1) == VK_GPA_FOOTPRINT_OVERLAP);
    CHECK(vk_gpa_footprint_query(old_proof, (VkDeviceMemory)(uintptr_t)0x1230, 4096+24, 4, 1) == VK_GPA_FOOTPRINT_DISJOINT);
    vk_gpa_footprint_retain(old_proof);

    vk_gpa_unmap(gva, gva + page, old, NULL);
    complete_callbacks();
    VkGpaWriteScope *hole = vk_gpa_write_begin_at(&write, 1, 1, (RcRegistryPosition){1, 5});
    VkGpaBinding *hole_bank = capture(hole, 4, &hole_desc, &hole_generation);

    CHECK(hole_bank && address(hole_desc, gva + 20, 0) == 0 && hole_generation > old_generation);
    CHECK(address(old_desc, gva + 20, 0) == (uintptr_t)physical_a + 20 && a.refs == 1);

    uint32_t successor = vk_gpa_map(gva, gva + page, physical_b, gva, 0, (VkGpaSourceOwner){&b, REGULAR_STORAGE_NATIVE_POOL, (VkDeviceMemory)(uintptr_t)0x4560, 8192, page, 1});
    CHECK(successor == old);
    VkGpaWriteScope *later = vk_gpa_write_begin_at(&write, 1, 1, (RcRegistryPosition){1, 7});
    VkGpaBinding *later_bank = capture(later, 6, &new_desc, &new_generation);
    CHECK(later_bank && b.refs == 1 && address(new_desc, gva + 20, 0) == (uintptr_t)physical_b + 20);
    CHECK(new_generation > hole_generation && address(old_desc, gva + 20, 0) == (uintptr_t)physical_a + 20);
    const unsigned calls = flushed_tables;
    VkGpaBinding *same = capture(later, 6, &new_desc, &new_generation);
    CHECK(same == later_bank && b.refs == 1 && flushed_tables == calls);
    vk_gpa_binding_release(same);
    vk_gpa_write_complete(earlier, 1);
    CHECK(completed == 1 && last_uncertain == 0);
    vk_gpa_binding_release(earlier_bank);
    CHECK(a.refs == 1);

    const VkBuffer mirror_b = (VkBuffer)(uintptr_t)0x40440000;
    uint32_t mirror = vk_gpa_remap(gva, gva + page, successor, mirror_b, gva, 1,
                                  (VkGpaSourceOwner){&b, REGULAR_STORAGE_NATIVE_MIRROR, (VkDeviceMemory)(uintptr_t)0x7890, 12288, page, 0});
    CHECK(mirror && mirror != successor);
    VkGpaWriteScope *mirrored = vk_gpa_write_begin_at(&write, 1, 1, (RcRegistryPosition){1, 9});
    VkGpaBinding *mirror_bank = capture(mirrored, 8, &mirror_desc, &mirror_generation);
    CHECK(mirror_bank && b.refs == 2 && b.mirror_refs == 1 && projected_tables == 4);
    CHECK(address(mirror_desc, gva + 20, 0) == (uintptr_t)mirror_b + 20);
    CHECK(address(mirror_desc, gva + 20, 1) == (uintptr_t)physical_b + 20);
    vk_gpa_binding_confirm(mirrored, mirror_bank);
    const VkGpaNativeFootprint *dual = vk_gpa_write_footprint(mirrored);
    CHECK(vk_gpa_footprint_count(dual) == 2);
    CHECK(vk_gpa_footprint_query(dual, (VkDeviceMemory)(uintptr_t)0x7890, 12288+20, 4, 1) == VK_GPA_FOOTPRINT_OVERLAP);
    CHECK(vk_gpa_footprint_query(dual, (VkDeviceMemory)(uintptr_t)0x4560, 8192+20, 4, 0) == VK_GPA_FOOTPRINT_OVERLAP);
    CHECK(vk_gpa_footprint_query(dual, (VkDeviceMemory)(uintptr_t)0x9870, 8192+20, 4, 0) == VK_GPA_FOOTPRINT_UNPROVED);
    CHECK(vk_gpa_footprint_query(dual, (VkDeviceMemory)(uintptr_t)0x9870, 8192+20, 4, 1) == VK_GPA_FOOTPRINT_DISJOINT);
    CHECK(address(new_desc, gva + 20, 0) == (uintptr_t)physical_b + 20);

    uint32_t replacement = vk_gpa_remap_plain(gva, gva + page, mirror, physical_b, gva, 1,
                                              (VkGpaSourceOwner){&b, REGULAR_STORAGE_NATIVE_POOL, (VkDeviceMemory)(uintptr_t)0x4560, 8192, page, 1});
    CHECK(replacement && replacement != mirror);
    VkGpaWriteScope *overflow = vk_gpa_write_begin_at(&write, 1, 1, (RcRegistryPosition){1, 11});
    VkDescriptorBufferInfo fresh;
    uint64_t refreshed;
    CHECK(!capture(overflow, 10, &fresh, &refreshed));
    vk_gpa_write_cancel(hole);
    vk_gpa_binding_release(hole_bank);
    VkGpaBinding *fresh_bank = capture(overflow, 10, &fresh, &refreshed);
    CHECK(fresh_bank && refreshed > mirror_generation && projected_tables == 4);
    CHECK(address(fresh, gva + 20, 0) == (uintptr_t)physical_b + 20);

    vk_gpa_write_cancel(later); vk_gpa_binding_release(later_bank);
    vk_gpa_write_cancel(mirrored); vk_gpa_binding_release(mirror_bank);
    vk_gpa_write_cancel(overflow); vk_gpa_binding_release(fresh_bank);
    vk_gpa_binding_release(earlier_bank);
    CHECK(!a.refs && !b.refs && !b.mirror_refs && canceled == 4);
    CHECK(vk_gpa_footprint_query(old_proof, (VkDeviceMemory)(uintptr_t)0x1230, 4096+20, 4, 1) == VK_GPA_FOOTPRINT_OVERLAP);
    vk_gpa_footprint_release(old_proof);
    // The real Field inventory has 46 separated authored ranges. Prove a larger shape can hold every range
    // and answer a late hit and the separating gap without first creating a new table generation.
    enum { MANY = 57 };
    VkGpaEffectRange many[MANY];
    for (unsigned i = 0; i < MANY; ++i) many[i] = (VkGpaEffectRange){gva + i*8, 4};
    VkGpaWriteScope *larger = vk_gpa_write_begin_at(many, MANY, 1, (RcRegistryPosition){1, 13});
    VkGpaBinding *large_bank = capture(larger, 12, &fresh, &refreshed);
    CHECK(large_bank && !vk_gpa_write_footprint(larger));
    vk_gpa_binding_confirm(larger, large_bank);
    const VkGpaNativeFootprint *large = vk_gpa_write_footprint(larger);
    CHECK(vk_gpa_footprint_count(large) == MANY);
    CHECK(vk_gpa_footprint_query(large, (VkDeviceMemory)(uintptr_t)0x4560, 8192+(MANY-1)*8, 4, 1) ==
          VK_GPA_FOOTPRINT_OVERLAP);
    CHECK(vk_gpa_footprint_query(large, (VkDeviceMemory)(uintptr_t)0x4560, 8192+(MANY-1)*8-4, 4, 1) ==
          VK_GPA_FOOTPRINT_DISJOINT);
    const unsigned charged = optional_host_charges;
    VkGpaWriteScope *repeat = vk_gpa_write_begin_at(many, MANY, 1, (RcRegistryPosition){1, 15});
    VkGpaBinding *same_bank = capture(repeat, 14, &fresh, &refreshed);
    CHECK(same_bank == large_bank);
    vk_gpa_binding_confirm(repeat, same_bank);
    CHECK(vk_gpa_write_footprint(repeat) == large && optional_host_charges == charged);
    vk_gpa_write_cancel(repeat); vk_gpa_binding_release(same_bank);
    vk_gpa_write_complete(larger, 1); vk_gpa_binding_release(large_bank);
    vk_gpa_unmap(gva, gva + page, replacement, NULL);
    complete_callbacks();
    vk_gpa_shutdown();
    CHECK(!live_allocs && !live_host_charges);
    printf("GPA table ownership: A/hole/B, record ABA, retained twin, completed and canceled holds, 57 distinct physical slices, indexed overlap/gap, charge-free exact scope reuse and balanced retirement passed\n");
    return 0;
}

