"""Add opt-in owner lifecycle receipts to actual concrete shared-budget allocations."""
from pathlib import Path

HERE = Path(__file__).resolve().parent
HEADER = r"""#pragma once

typedef enum {
    BUDGET_GPA_HOST, BUDGET_GPA_TABLE, BUDGET_GPA_ZERO, BUDGET_GPA_SCRATCH,
    BUDGET_ZERO_BUFFER, BUDGET_SINK_BUFFER, BUDGET_SAMPLED_STANDIN, BUDGET_STORAGE_STANDIN,
    BUDGET_BC_STANDIN, BUDGET_FALLBACK_SCRATCH, BUDGET_TONE_MAP, BUDGET_BREADCRUMBS,
    BUDGET_CONCRETE_COUNT
} VkConcreteBudgetRole;

typedef enum {
    BUDGET_MATERIALIZED, BUDGET_RELEASED, BUDGET_PENDING
} VkConcreteBudgetPhase;

void vk_concrete_budget_note(VkConcreteBudgetRole, VkConcreteBudgetPhase, uint64_t);
uint64_t vk_concrete_budget_size(VmaAllocation);
void vk_concrete_budget_buffer_destroy(VkConcreteBudgetRole, VmaAllocator, VkBuffer, VmaAllocation);
void vk_concrete_budget_image_destroy(VkConcreteBudgetRole, VmaAllocator, VkImage, VmaAllocation);

static inline void vk_concrete_budget_native(VkConcreteBudgetRole role, VmaAllocation allocation) {
    vk_concrete_budget_note(role, BUDGET_MATERIALIZED, vk_concrete_budget_size(allocation));
}
"""
MEMORY = r"""
typedef struct {
    uint64_t bytes, taken, released, pending;
    unsigned printed[3];
} ConcreteBudgetEvidence;
static ConcreteBudgetEvidence concrete_evidence[BUDGET_CONCRETE_COUNT];
static const char *const concrete_names[BUDGET_CONCRETE_COUNT] = {
    "gpa-host", "gpa-table", "gpa-zero", "gpa-scratch", "zero-buffer", "sink-buffer",
    "sampled-standin", "storage-standin", "bc-standin", "fallback-scratch", "tone-map", "breadcrumbs",
};

static int concrete_budget_trace(void) {
    static int mode;
    int value = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (!value) {
        value = rt_knob("CONCRETE_BUDGET_TRACE", "0") ? 2 : 1;
        __atomic_store_n(&mode, value, __ATOMIC_RELAXED);
    }
    return value == 2;
}

uint64_t vk_concrete_budget_size(VmaAllocation allocation) {
    RcAdmissionVector cost;
    if (!concrete_budget_trace() || resource_core_vma_allocation_cost(allocation, &cost) != RC_ADMISSION_OK) return 0;
    uint64_t total = 0;
    for (unsigned heap = RC_BUDGET_GPU_FIRST; heap < RC_ADMISSION_MAX_DOMAINS; ++heap)
        total += cost.amount[heap];
    return total;
}

void vk_concrete_budget_note(VkConcreteBudgetRole role, VkConcreteBudgetPhase phase, uint64_t bytes) {
    if (!bytes || !concrete_budget_trace()) return;
    static const char *const phases[] = {"materialized", "released", "pending"};
    ConcreteBudgetEvidence *item = &concrete_evidence[role];
    if (phase == BUDGET_MATERIALIZED) {
        __atomic_fetch_add(&item->taken, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&item->bytes, bytes, __ATOMIC_RELAXED);
    } else if (phase == BUDGET_RELEASED) {
        __atomic_fetch_add(&item->released, 1, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&item->bytes, bytes, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&item->pending, 1, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&item->bytes, bytes, __ATOMIC_RELAXED);
    }
    if (__atomic_fetch_add(&item->printed[phase], 1, __ATOMIC_RELAXED) < 4)
        rt_log("resource-core concrete-budget owner role=%s phase=%s bytes=%llu world=%d",
               concrete_names[role], phases[phase], (unsigned long long)bytes, frame_step_world_us() >= 0);
}

void vk_concrete_budget_buffer_destroy(VkConcreteBudgetRole role, VmaAllocator allocator, VkBuffer buffer,
                                       VmaAllocation allocation) {
    const uint64_t bytes = vk_concrete_budget_size(allocation);
    resource_core_vma_destroy_buffer(allocator, buffer, allocation);
    vk_concrete_budget_note(role, BUDGET_RELEASED, bytes);
}

void vk_concrete_budget_image_destroy(VkConcreteBudgetRole role, VmaAllocator allocator, VkImage image,
                                      VmaAllocation allocation) {
    const uint64_t bytes = vk_concrete_budget_size(allocation);
    resource_core_vma_destroy_image(allocator, image, allocation);
    vk_concrete_budget_note(role, BUDGET_RELEASED, bytes);
}

static void concrete_budget_world(void) {
    static unsigned printed;
    if (!concrete_budget_trace() || frame_step_world_us() < 0 || __atomic_exchange_n(&printed, 1, __ATOMIC_RELAXED)) return;
    for (unsigned role = 0; role < BUDGET_CONCRETE_COUNT; ++role) {
        const ConcreteBudgetEvidence *item = &concrete_evidence[role];
        rt_log("resource-core concrete-budget live role=%s materialized=%llu released=%llu pending=%llu bytes=%llu",
               concrete_names[role], (unsigned long long)__atomic_load_n(&item->taken, __ATOMIC_RELAXED),
               (unsigned long long)__atomic_load_n(&item->released, __ATOMIC_RELAXED),
               (unsigned long long)__atomic_load_n(&item->pending, __ATOMIC_RELAXED),
               (unsigned long long)__atomic_load_n(&item->bytes, __ATOMIC_RELAXED));
    }
}
"""


def one(src, old, new):
    if src.count(old) != 1:
        raise ValueError(f"Expected one allocation receipt anchor: {old[:120]}")
    return src.replace(old, new, 1)


def attach(src):
    anchor = '#include "resource_core_vma.h"'
    return one(src, anchor, anchor + '\n#include "vk_concrete_budget.h"')


def memory(src):
    src = attach(src)
    anchor = "void vk_mem_census(uint64_t frame) {"
    return one(src, anchor, MEMORY + "\n" + anchor + "\n    concrete_budget_world();")


def gpa(src):
    src = attach(src)
    anchor = "    G.nblocks = 1, G.nrec = 1;"
    src = one(src, anchor, """    vk_concrete_budget_native(BUDGET_GPA_TABLE, G.alloc);
    vk_concrete_budget_native(BUDGET_GPA_ZERO, G.dummy_alloc);
    vk_concrete_budget_native(BUDGET_GPA_SCRATCH, G.scratch_alloc);
""" + anchor)
    anchor = '        rt_fatal("vk_gpa: host table lost its shared budget reservation");'
    src = one(src, anchor, anchor + "\n    vk_concrete_budget_note(BUDGET_GPA_HOST, BUDGET_MATERIALIZED, host_bytes);")
    for field, allocation, role in (("buf", "alloc", "TABLE"), ("dummy", "dummy_alloc", "ZERO"),
                                     ("scratch", "scratch_alloc", "SCRATCH")):
        anchor = f"if (G.{field}) resource_core_vma_destroy_buffer(c->vma, G.{field}, G.{allocation});"
        src = one(src, anchor, f"""if (G.{field}) {{
        if (G.state > 0) vk_concrete_budget_buffer_destroy(BUDGET_GPA_{role}, c->vma, G.{field}, G.{allocation});
        else resource_core_vma_destroy_buffer(c->vma, G.{field}, G.{allocation});
    }}""")
    marker = '            rt_fatal("vk_gpa: host table budget retirement failed");'
    return one(src, marker, marker + """
        const uint64_t host_bytes = (uint64_t)WORDS * sizeof *G.cpu + (uint64_t)RECS * sizeof *G.free_recs;
        vk_concrete_budget_note(BUDGET_GPA_HOST, BUDGET_RELEASED, host_bytes);""")


def draw(src):
    src = attach(src)
    markers = (
        ("    memset(info.pMappedData, 0, ZERO_BYTES);", "ZERO_BUFFER", "Z.zalloc"),
        (' != VK_SUCCESS) rt_fatal("vk: sink buffer failed");', "SINK_BUFFER", "Z.sink_alloc"),
        ('        make_dummy(i, VK_FORMAT_R8G8B8A8_UNORM, &DUMMY_SAMPLED, &Z.img[i].image, &Z.img[i].alloc, &Z.img[i].view, &Z.img[i].sview);',
         "SAMPLED_STANDIN", "Z.img[i].alloc"),
        ('            make_dummy(di, fmt, &DUMMY_STORAGE, &SD[i].image, &SD[i].alloc, &SD[i].view, &SD[i].sview);',
         "STORAGE_STANDIN", "SD[i].alloc"),
    )
    for marker, role, alloc in markers:
        if role == "SAMPLED_STANDIN":
            body = "    for (int i = 0; i < DV_COUNT; i++)\n" + marker
            src = one(src, body, "    for (int i = 0; i < DV_COUNT; i++) {\n" + marker +
                f"\n        vk_concrete_budget_native(BUDGET_{role}, {alloc});\n    }}")
        else:
            src = one(src, marker, marker + "\n" + ("            " if role == "STORAGE_STANDIN" else "    ") +
                f"vk_concrete_budget_native(BUDGET_{role}, {alloc});")
    for kind, role, prefix in (("buffer", "ZERO_BUFFER", "Z.zbuf"), ("buffer", "SINK_BUFFER", "Z.sink"),
                                ("image", "SAMPLED_STANDIN", "Z.img[i].image"),
                                ("image", "STORAGE_STANDIN", "SD[i].image"),
                                ("image", "FALLBACK_SCRATCH", "fallback_images[i].img")):
        src = one(src, f"resource_core_vma_destroy_{kind}(c->vma, {prefix},",
                   f"vk_concrete_budget_{kind}_destroy(BUDGET_{role}, c->vma, {prefix},")
    a = src.index("static VkImage fallback_scratch(")
    b = src.index("\n}\n", a)
    sub = src[a:b]
    lines = [line for line in sub.splitlines() if "fallback_images[fallback_count++" in line or "a, fallback_count++" in line]
    marker, = lines
    return src[:a] + one(sub, marker, marker + "\n    vk_concrete_budget_native(BUDGET_FALLBACK_SCRATCH, a);") + src[b:]


def exec_state(src):
    src = attach(src)
    marker = "    bcs[nbcs++] = s;"
    src = one(src, marker, marker + "\n    vk_concrete_budget_native(BUDGET_BC_STANDIN, s.alloc);")
    # A stand-in removed during rendering is deferred by the established queue-owned allocation.
    marker = "            vk_defer_image(bcs[i].img, bcs[i].alloc);"
    if src.count(marker) == 1:
        src = one(src, marker, """            vk_concrete_budget_note(BUDGET_BC_STANDIN, BUDGET_PENDING, vk_concrete_budget_size(bcs[i].alloc));
""" + marker)
    return one(src, "resource_core_vma_destroy_image(c->vma, old->img, old->alloc)",
               "vk_concrete_budget_image_destroy(BUDGET_BC_STANDIN, c->vma, old->img, old->alloc)")


def crumbs(src):
    src = attach(src)
    a = "    words = info.pMappedData;"
    src = one(src, a, a + "\n    vk_concrete_budget_native(BUDGET_BREADCRUMBS, alloc);")
    return one(src, "resource_core_vma_destroy_buffer(c->vma, buf, alloc)",
               "vk_concrete_budget_buffer_destroy(BUDGET_BREADCRUMBS, c->vma, buf, alloc)")


def tonemap(src):
    src = attach(src)
    marker = "        vk_defer_image(TM.out, TM.out_alloc);"
    src = one(src, marker, """        vk_concrete_budget_note(BUDGET_TONE_MAP, BUDGET_PENDING, vk_concrete_budget_size(TM.out_alloc));
""" + marker)
    marker = "    TM.out_alloc = allocation;"
    src = one(src, marker, marker + "\n    vk_concrete_budget_native(BUDGET_TONE_MAP, allocation);")
    return one(src, "resource_core_vma_destroy_image(c->vma, TM.out, TM.out_alloc)",
               "vk_concrete_budget_image_destroy(BUDGET_TONE_MAP, c->vma, TM.out, TM.out_alloc)")


def instrument(payloads):
    transforms = {"vk_memory.c": memory, "vk_gpa.c": gpa, "vk_exec_draw.c": draw,
                  "vk_exec.c": exec_state, "vk_crumbs.c": crumbs, "vk_tonemap.c": tonemap}
    for name, transform in transforms.items():
        key = "runtime/" + name
        payloads[key] = transform(payloads[key].decode("utf-8")).encode("utf-8")
    payloads["runtime/vk_concrete_budget.h"] = HEADER.encode("utf-8")
