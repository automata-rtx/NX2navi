from pathlib import Path
import json
from textwrap import dedent

root = Path(__file__).resolve().parent
base = root / "baseline/runtime"
lane = root / "lane/runtime"
lane.mkdir(parents=True, exist_ok=True)
changes = set()

def read(name):
    return (lane / name if name in changes else base / name).read_text(encoding="utf-8")

def save(name, code):
    (lane / name).write_text(code, encoding="utf-8", newline="")
    changes.add(name)

def one(name, old, new):
    code = read(name)
    if code.count(old) != 1:
        raise SystemExit(f"{name} unexpected anchor count {code.count(old)}: {old[:140]!r}")
    save(name, code.replace(old, new, 1))

def all_expected(name, old, new, count):
    code = read(name)
    if code.count(old) != count:
        raise SystemExit(f"{name} unexpected anchor count {code.count(old)}: {old[:140]!r}")
    save(name, code.replace(old, new))

draw = "vk_exec_draw.c"
usnap = "vk_usnap.c"
mem = "vk_memory.c"
sync = "vk_sync.c"

one(mem, "int vk_mem_cpu_visible_span(", dedent("""\
    #include "vk_regular_buffer.h"

    // A selected mirror can contain later or unpublished GPU bytes. An ordinary raw read may adopt only
    // the direct host import, without running the legacy mirror selector under the acquired input.
    int vk_regular_raw_origin(uint64_t address, uint64_t size, const VkMemSpan *span) {
        if (!span->pool || !size || size > span->avail || span->alloc || nvn_gpu_only(address) ||
            (span->cls != VK_MCLS_HOST_CACHED && span->cls != VK_MCLS_HOST_UNC)) return 0;
        plat_mutex_lock_shared(&pool_lock);
        const pidx_ent *entry = pidx_find(&pool_index, address, size);
        const PoolRec *pool = entry ? entry->buf : NULL;
        int current = pool && pool == span->pool && pool->kind == POOL_IMPORT && !pool->smap &&
            span->buffer == pool->buf && address >= pool->import_lo && address < pool->import_hi &&
            size <= pool->import_hi - address && span->offset == address - pool->import_lo &&
            pool->mstate != MS_ON && pool->mstate != MS_CREATING;
        plat_mutex_unlock_shared(&pool_lock);
        return current;
    }

    int vk_mem_cpu_visible_span("""))
one(sync, "int vk_sync_fence_wait(uint64_t value, uint64_t timeout_ns) {", dedent("""\
    #include "vk_regular_buffer.h"

    static int regular_capacity_ready(const RcVmaDependency *dependency, int (*spare_ready)(void *), void *context) {
        if (spare_ready && spare_ready(context)) return 1;
        if (!dependency->selected) return 0;
        RcBudgetReadiness now;
        resource_core_budget_readiness(1, &now);
        return resource_core_vma_dependency_ready(dependency, &now);
    }

    // The caller owns its open recording. Only earlier work actually handed to the queue can unblock this wait.
    // Its completion performs retire/cache handback without needing the replay or any source/arena locks here.
    int vk_regular_buffer_progress(const RcVmaDependency *dependency, uint64_t original, uint64_t earlier,
                                   int (*spare_ready)(void *), void *context) {
        if (vk_device_is_lost()) return 0;
        if (regular_capacity_ready(dependency, spare_ready, context)) return 1;
        if (dependency->selected) {
            RcBudgetProgress progress;
            resource_core_budget_service(1, &dependency->peak, &progress);
            resource_core_budget_refresh();
        }
        if (regular_capacity_ready(dependency, spare_ready, context)) return 1;
        if (!earlier || !original || earlier >= original || earlier > vk_sync_handed_final_fence()) return 0;
        const uint64_t deadline = kern_now_ns() + 2000000000ull;
        while (!vk_device_is_lost() && kern_now_ns() < deadline) {
            vk_sync_fence_wait(earlier, 50000000ull);
            vk_mem_collect();
            resource_core_budget_refresh();
            if (regular_capacity_ready(dependency, spare_ready, context)) return 1;
            if (vk_sync_fence_done() >= earlier) resource_core_budget_wait(5);
        }
        return 0;
    }

    int vk_sync_fence_wait(uint64_t value, uint64_t timeout_ns) {"""))

one(usnap, '#include "vk.h"', '#include "vk.h"\n#include "vk_regular_buffer.h"')
one(usnap, "    uint64_t size;\n} Arena;", "    uint64_t size, fence;\n"
    "    struct Arena *active_next;\n    uint32_t refs;\n    RcBudgetTicket cpu_budget;\n} Arena;")
one(usnap, "static Arena *free_arenas;", "static Arena *free_arenas, *active_arenas;")
s = read(usnap)
a = s.index("static Arena *arena_get(")
b = s.index("static void collect_binding(", a)
new = (root / "vk_regular_snapshot_impl.inc").read_text(encoding="utf-8")
save(usnap, s[:a] + new + "\n" + s[b:])
one(usnap, "    if (vk_dlaa_available()) {\n        if (!a->cpu && !(a->cpu = malloc(a->size))) rt_fatal(\"vk_usnap: out of memory\");\n        dst = a->cpu;\n    }",
    "    if (vk_dlaa_available() && a->cpu) dst = a->cpu;")
one(usnap, "arena_get(t->total)", "arena_get(t->total, 0)")
one(usnap, "arena_get(total)", "arena_get(total, fence)")
one(usnap, "        U.arena = t->arena, t->arena = NULL;", "        U.arena = t->arena, t->arena = NULL;\n"
    "        plat_mutex_lock(&free_lock);\n        U.arena->fence = U.fence;\n        plat_mutex_unlock(&free_lock);")
one(usnap, "static void taken_free(Taken *t) {\n    if (t->arena) arena_done(t->arena);",
    "static void taken_free(Taken *t) {\n    if (t->arena) vk_regular_snapshot_release(t->arena);")
one(usnap, "    if (U.arena) vk_completion_add(fence, arena_done, U.arena), U.arena = NULL;",
    "    if (U.arena) vk_completion_add_owned(fence, arena_done, arena_cancel, U.arena), U.arena = NULL;")
one(usnap, "    for (Arena *a = free_arenas, *next; a; a = next) next = a->next, vmaDestroyBuffer(vk_ctx()->vma, a->buf, a->alloc), free(a->cpu), free(a);",
    "    for (Arena *a = free_arenas, *next; a; a = next) { next = a->next; arena_destroy(a); }")
one(usnap, "static const Reg *lease_region(", dedent("""\
    void *vk_regular_snapshot_hold(const VkUsnapLease *lease, VkDescriptorBufferInfo descriptor) {
        if (!vk_usnap_lease_valid(lease)) return NULL;
        const Reg *region = &U.reg[lease->region];
        Arena *arena = U.arena;
        if (!arena || descriptor.buffer != arena->buf || descriptor.range != lease->size ||
            descriptor.offset != region->off + lease->addr - region->lo) return NULL;
        __atomic_add_fetch(&arena->refs, 1, __ATOMIC_RELAXED);
        return arena;
    }

    static const Reg *lease_region("""))


one(draw, '#include "vk.h"', '#include "vk.h"\n#include "vk_regular_buffer.h"\n#include "vk_regular_buffer_layout.h"')
one(draw, "typedef struct { VkBuffer buf; VmaAllocation alloc; uint8_t *map; uint64_t size, used; } Chunk;",
    dedent("""\
    typedef struct ScratchUse {
        struct ScratchUse *next;
        VmaAllocation alloc;
        uint64_t size, fence;
    } ScratchUse;
    typedef struct { VkBuffer buf; VmaAllocation alloc; uint8_t *map; uint64_t size, used; ScratchUse *use; } Chunk;"""))
one(draw, "    uint32_t packet_bytes;\n} CbRes;",
    "    uint32_t packet_bytes;\n"
    "    void *regular_arena;\n"
    "    uint64_t regular_capture, regular_owner;\n} CbRes;")
one(draw, "static int nspare_pool, nspare_chunk;", "static int nspare_pool, nspare_chunk;\nstatic ScratchUse *scratch_active;")
one(draw, "typedef struct DrawCtx {", "typedef struct DrawCtx {\n"
    "    const VkExec *regular_scope;\n"
    "    RcRegistryPosition regular_position;\n"
    "    VkRegularBufferRead regular_reads[32];\n"
    "    unsigned regular_count;")
one(draw, "    for (int i = 0; i < r->nchunks; i++) {\n        plat_mutex_lock(&spare_lock);",
    "    vk_regular_snapshot_release(r->regular_arena);\n"
    "    for (int i = 0; i < r->nchunks; i++) {\n        plat_mutex_lock(&spare_lock);\n"
    "        scratch_detach_locked(&r->chunks[i]);")
one(draw, "static void cb_finish(", "static void scratch_detach_locked(Chunk *);\n\nstatic void cb_finish(")
one(draw, "        if (!kept) vmaDestroyBuffer(c->vma, r->chunks[i].buf, r->chunks[i].alloc);",
    "        if (!kept) resource_core_vma_destroy_buffer(c->vma, r->chunks[i].buf, r->chunks[i].alloc);")
one(draw, "    for (int i = 0; i < nspare_chunk; i++) vmaDestroyBuffer(c->vma, spare_chunk[i].buf, spare_chunk[i].alloc);",
    "    for (int i = 0; i < nspare_chunk; i++) resource_core_vma_destroy_buffer(c->vma, spare_chunk[i].buf, spare_chunk[i].alloc);")
s = read(draw)
a = s.index("static uint8_t *scratch(")
b = s.index("static void note_written(", a)
save(draw, s[:a] + (root / "vk_regular_scratch_impl.inc").read_text(encoding="utf-8") + "\n" + s[b:])
one(draw, "// A buffer descriptor for [addr, addr+size) of guest memory:", '#include "vk_regular_buffer_draw.inc"\n\n'
    "// A buffer descriptor for [addr, addr+size) of guest memory:")
one(draw,
    "        int snapped = b->size && (cx->prep_capture\n"
    "            ? vk_usnap_find_lease(b->addr, b->size < max ? b->size : max, align, &bi, cx->prep_capture)\n"
    "            : vk_usnap_find(b->addr, b->size < max ? b->size : max, align, &bi));\n"
    "        if (snapped) {   // as of the submit call",
    "        uint64_t extent = b->size < max ? b->size : max;\n"
    "        uint32_t member = (uint32_t)(st * 32 + slot);\n"
    "        VkRegularBufferRead *acquired = regular_lookup(ex, REGULAR_BUFFER_UBO, member, b->addr, extent);\n"
    "        if (acquired) return acquired->descriptor;\n"
    "        VkUsnapLease lease;\n"
    "        int snapped = extent && vk_usnap_find_lease(b->addr, extent, align, &bi, &lease);\n"
    "        if (cx->prep_capture) *cx->prep_capture = snapped ? lease : (VkUsnapLease){0};\n"
    "        if (snapped) {   // as of the submit call\n"
    "            regular_submit_snapshot(ex, st, slot, &lease, bi);")
one(draw, "        if (bind_range(ex, b->addr, b->size, align, max, VK_MUSE_UBO, 0, &bi)) return bi;",
    "        if (regular_descriptor_raw(ex, REGULAR_BUFFER_UBO, member, b->addr, b->size, align, max, &bi)) return bi;\n"
    "        if (bind_range(ex, b->addr, b->size, align, max, VK_MUSE_UBO, 0, &bi)) return bi;")
one(draw, "        if (bind_range(ex, b->addr - lead, b->size ? b->size + lead : 0, align, max, ubo ? VK_MUSE_UBO : VK_MUSE_SSBO,",
    "        int direct_ubo;\n        int direct = ssbo_slot(r, st, &direct_ubo);\n"
    "        if (!written && !r->ptr && !direct_ubo && st != NVN_STAGE_CS && direct >= 0 && direct < 16 &&\n"
    "            b->size && b->size <= UINT64_MAX - lead && regular_descriptor_raw(ex, REGULAR_BUFFER_SSBO,\n"
    "                (uint32_t)(st * 32 + direct), b->addr - lead, b->size + lead, align, max, &bi)) return bi;\n"
    "        if (bind_range(ex, b->addr - lead, b->size ? b->size + lead : 0, align, max, ubo ? VK_MUSE_UBO : VK_MUSE_SSBO,")
one(draw, "    cpu_sample_draw_begin(ex);", "    regular_begin(ex);\n"
    "    cx->regular_graphics = info->bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;\n"
    "    cpu_sample_draw_begin(ex);")
one(draw, "    uint64_t bytes = (uint64_t)d->count * isize[d->itype];\n    VkMemSpan sp;",
    "    uint64_t bytes = regular_index_size(d->itype, (uint32_t)d->count);\n    VkMemSpan sp = {0};")
one(draw, "    if (!pinned_indices && !vk_mem_resolve(d->ibuf, bytes, &sp))",
    "    VkRegularBufferRead acquired;\n"
    "    VkIndexType type = d->itype == NVN_INDEX_TYPE_UNSIGNED_INT ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;\n"
    "    int retained = !pinned_indices && regular_raw_input(ex, REGULAR_BUFFER_INDEX, (uint32_t)d->itype, d->ibuf,\n"
    "        bytes, isize[d->itype], type, d->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE, restart, &acquired);\n"
    "    if (!retained && !pinned_indices && !vk_mem_resolve(d->ibuf, bytes, &sp))")
one(draw, "    if (d->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE) {   // no uint8 index type here:",
    "    if (retained) {\n"
    "        sp.buffer = acquired.descriptor.buffer;\n"
    "        sp.offset = acquired.descriptor.offset;\n"
    "        vkCmdBindIndexBuffer(ex->cb, sp.buffer, sp.offset, acquired.index_type);\n"
    "        ex->recorded++;\n"
    "        vk_mem_count(VK_MCLS_SCRATCH, VK_MUSE_IB, acquired.descriptor.range);\n"
    "    } else if (d->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE) {   // no uint8 index type here:")
s = read(draw)
# Attach the established native issue hooks without introducing pre-bind or declined-path receipts.
n = s.count("cpu_sample_draw_issued(ex);")
assert n >= 5
save(draw, s.replace("cpu_sample_draw_issued(ex);", "cpu_sample_draw_issued(ex); regular_buffer_issued(ex);"))
private = ["vk_regular_buffer.h", "vk_regular_buffer_layout.h", "vk_regular_buffer_draw.inc"]

# Keep the normal prepared descriptor cache. A validated snapshot lease can feed the buffer receipt
# without executing the original resolver again.
prep = "vk_bind_prepared.h"
one(draw, "    uint32_t dormant_index;\n    uint8_t heap_owned",
    "    uint32_t dormant_index;\n    uint32_t regular_snapshot_desc, regular_snapshot_member;\n    uint8_t heap_owned")
one(prep, "        out->buffer = ubo_info(ex, op->stage, in->slot);\n        prepared_buffer_end(ex, in, s);",
    "        out->buffer = ubo_info(ex, op->stage, in->slot);\n"
    "        if (p->regular_snapshot_desc == j + 1 && !s->lease.capture) p->regular_snapshot_desc = 0;\n"
    "        if (s->lease.capture && !p->regular_snapshot_desc) {\n"
    "            p->regular_snapshot_desc = j + 1;\n"
    "            p->regular_snapshot_member = (uint32_t)(op->stage * 32 + in->slot);\n"
    "        }\n"
    "        prepared_buffer_end(ex, in, s);")
one(draw, "        RWT_CALL(RWT_STAGE_RESOLVE, prepared_resolve(ex, prepared, prep_mode == 2));",
    "        RWT_CALL(RWT_STAGE_RESOLVE, prepared_resolve(ex, prepared, prep_mode == 2));\n"
    "        if (prepared->regular_snapshot_desc) {\n"
    "            uint32_t j = prepared->regular_snapshot_desc - 1, member = prepared->regular_snapshot_member;\n"
    "            regular_submit_snapshot(ex, (int)(member / 32), (int)(member % 32), &prepared->slot[j].lease, d[j].buffer);\n"
    "        }")
one(draw, "        if (regular_descriptor_raw(ex, REGULAR_BUFFER_UBO, member, b->addr, b->size, align, max, &bi)) return bi;\n"
    "        if (bind_range(ex, b->addr, b->size, align, max, VK_MUSE_UBO, 0, &bi)) return bi;",
    "        if (bind_range(ex, b->addr, b->size, align, max, VK_MUSE_UBO, 0, member, &bi)) return bi;")
one(draw, "            if (c1 < len && bind_range(ex, (uint64_t)(uintptr_t)code + c1, len - c1, align, max, VK_MUSE_UBO, 0, &bi)) {",
    "            if (c1 < len && bind_range(ex, (uint64_t)(uintptr_t)code + c1, len - c1, align, max, VK_MUSE_UBO, 0, UINT32_MAX, &bi)) {")
one(draw, "        if (!written && !r->ptr && !direct_ubo && st != NVN_STAGE_CS && direct >= 0 && direct < 16 &&\n"
    "            b->size && b->size <= UINT64_MAX - lead && regular_descriptor_raw(ex, REGULAR_BUFFER_SSBO,\n"
    "                (uint32_t)(st * 32 + direct), b->addr - lead, b->size + lead, align, max, &bi)) return bi;\n"
    "        if (bind_range(ex, b->addr - lead, b->size ? b->size + lead : 0, align, max, ubo ? VK_MUSE_UBO : VK_MUSE_SSBO,\n"
    "                       written, &bi)) {",
    "        int ordinary = !written && !r->ptr && !direct_ubo && st != NVN_STAGE_CS && direct >= 0 && direct < 16 &&\n"
    "            b->size && b->size <= UINT64_MAX - lead;\n"
    "        uint32_t member = ordinary ? (uint32_t)(st * 32 + direct) : UINT32_MAX;\n"
    "        if (bind_range(ex, b->addr - lead, b->size ? b->size + lead : 0, align, max, ubo ? VK_MUSE_UBO : VK_MUSE_SSBO,\n"
    "                       written, member, &bi)) {")
one(draw, "static int bind_range(VkExec *ex, uint64_t addr, uint64_t size, uint64_t align, uint64_t max, int use, int written,\n"
    "                      VkDescriptorBufferInfo *out) {\n    VkMemSpan sp;",
    "static int bind_range(VkExec *ex, uint64_t addr, uint64_t size, uint64_t align, uint64_t max, int use, int written,\n"
    "                      uint32_t regular_member, VkDescriptorBufferInfo *out) {\n"
    "    VkRegularBufferRole role = use == VK_MUSE_UBO ? REGULAR_BUFFER_UBO : REGULAR_BUFFER_SSBO;\n"
    "    if (!written && regular_member != UINT32_MAX && size) {\n"
    "        VkRegularBufferRead *retained = regular_lookup(ex, role, regular_member, addr, size < max ? size : max);\n"
    "        if (retained) { *out = retained->descriptor; return 1; }\n"
    "    }\n    VkMemSpan sp;")
one(draw, "    if (sp.alloc) return 0;\n    VkBuffer b;",
    "    if (sp.alloc) return 0;\n"
    "    if (!written && regular_member != UINT32_MAX && size && n == (size < max ? size : max) &&\n"
    "        regular_descriptor_raw(ex, role, regular_member, addr, n, align, &sp, out)) return 1;\n"
    "    VkBuffer b;")
one(draw, "    int retained = !pinned_indices && regular_raw_input(ex, REGULAR_BUFFER_INDEX, (uint32_t)d->itype, d->ibuf,\n"
    "        bytes, isize[d->itype], type, d->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE, restart, &acquired);",
    "    int retained = !pinned_indices && d->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE &&\n"
    "        regular_raw_input(ex, REGULAR_BUFFER_INDEX, (uint32_t)d->itype, d->ibuf,\n"
    "            bytes, isize[d->itype], type, 1, restart, NULL, &acquired);")
one(draw, "    VkRegularBufferRead acquired;\n    VkIndexType type",
    "    if (pinned_indices)\n"
    "        regular_retain_packed(ex, REGULAR_BUFFER_INDEX, (uint32_t)d->itype, d->ibuf, bytes, decl->indices,\n"
    "            d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32, restart);\n"
    "    VkRegularBufferRead acquired;\n    VkIndexType type")
one(draw, "    *out=v->descriptor;\n    if(written) {",
    "    *out=v->descriptor;\n"
    "    if (!written && v->immutable) regular_retain_packed(ex, REGULAR_BUFFER_SSBO,\n"
    "        (uint32_t)(st * 32 + v->binding), v->addr, v->descriptor.range, v->descriptor, VK_INDEX_TYPE_MAX_ENUM, 0);\n"
    "    if(written) {")
one(draw, "    const uint8_t *bytes;\n    int immutable,written;", "    const uint8_t *bytes;\n    CbRes *regular_owner;\n    int immutable,written;")
one(draw, "    VkDescriptorBufferInfo indices;\n    uint32_t vertex_lo", "    VkDescriptorBufferInfo indices;\n    CbRes *regular_index_owner;\n    uint32_t vertex_lo")
one(draw, "        v->descriptor=(VkDescriptorBufferInfo){buffer,offset,capture_size};v->bytes=copy;v->immutable=1;",
    "        v->descriptor=(VkDescriptorBufferInfo){buffer,offset,capture_size};v->bytes=copy;v->immutable=1;\n"
    "        v->regular_owner = cb_res(c->ex);")
one(draw, "    d->indices=(VkDescriptorBufferInfo){buffer,offset,bytes};d->vertex_lo=lo;",
    "    d->regular_index_owner = cb_res(ex);\n    d->indices=(VkDescriptorBufferInfo){buffer,offset,bytes};d->vertex_lo=lo;")
one(draw, "v->descriptor, VK_INDEX_TYPE_MAX_ENUM, 0);\n    if(written)", "v->descriptor, VK_INDEX_TYPE_MAX_ENUM, 0, v->regular_owner);\n    if(written)")
one(draw, "VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32, restart);\n    VkRegularBufferRead acquired;",
    "VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32, restart, decl->regular_index_owner);\n    VkRegularBufferRead acquired;")
one(usnap, "    uint32_t refs;\n    RcBudgetTicket cpu_budget;", "    uint32_t refs;\n    int prefilled;\n    RcBudgetTicket cpu_budget;")
one(usnap, "arena_get(t->total, 0)", "arena_get(t->total, 0, t->reg, t->nreg)")
one(usnap, "arena_get(total, fence)", "arena_get(total, fence, U.reg, U.nreg)")
one(usnap, "static void copy_regions(Arena *a, const Reg *reg, int nreg, uint64_t total, int par) {",
    "static void copy_regions(Arena *a, const Reg *reg, int nreg, uint64_t total, int par) {\n"
    "    if (a->prefilled) { a->prefilled = 0; return; }")
one(draw, "    struct ScratchUse *next;\n    VmaAllocation alloc;\n    uint64_t size, fence;",
    "    struct ScratchUse *next;\n    VkBuffer buffer;\n    VmaAllocation alloc;\n"
    "    uint8_t *map;\n    uint64_t size, fence;\n    uint32_t refs;")
one(draw, "static void scratch_detach_locked(Chunk *);", "static void scratch_release(ScratchUse *);")
one(draw, "    for (int i = 0; i < r->nchunks; i++) {\n        plat_mutex_lock(&spare_lock);\n"
    "        scratch_detach_locked(&r->chunks[i]);\n"
    "        int kept = r->chunks[i].size == CHUNK_BYTES && nspare_chunk < SPARE_CHUNKS;\n"
    "        if (kept) spare_chunk[nspare_chunk++] = r->chunks[i];\n        plat_mutex_unlock(&spare_lock);\n"
    "        if (!kept) resource_core_vma_destroy_buffer(c->vma, r->chunks[i].buf, r->chunks[i].alloc);\n    }",
    "    for (int i = 0; i < r->nchunks; i++) scratch_release(r->chunks[i].use);")
one(draw, "    unsigned regular_count;\n", "    unsigned regular_count;\n"
    "    VkCommandBuffer regular_batch_cb;\n    uint64_t regular_batch_scene;\n"
    "    struct { void *storage; uint64_t part; } regular_batch[8];\n    unsigned regular_batch_count;\n"
    "    int regular_graphics;\n")
one(draw, "    CbRes *regular_owner;\n    int immutable,written;", "    CbRes *regular_owner;\n    ScratchUse *regular_storage;\n    int immutable,written;")
one(draw, "    CbRes *regular_index_owner;\n    uint32_t vertex_lo", "    CbRes *regular_index_owner;\n    ScratchUse *regular_index_storage;\n    uint32_t vertex_lo")
one(draw, "        v->regular_owner = cb_res(c->ex);",
    "        v->regular_owner = cb_res(c->ex);\n        v->regular_storage = v->regular_owner->chunks[v->regular_owner->nchunks-1].use;")
one(draw, "    d->regular_index_owner = cb_res(ex);",
    "    d->regular_index_owner = cb_res(ex);\n"
    "    d->regular_index_storage = d->regular_index_owner->chunks[d->regular_index_owner->nchunks-1].use;")
one(draw, "VK_INDEX_TYPE_MAX_ENUM, 0, v->regular_owner);", "VK_INDEX_TYPE_MAX_ENUM, 0, v->regular_owner, v->regular_storage);")
one(draw, "restart, decl->regular_index_owner);", "restart, decl->regular_index_owner, decl->regular_index_storage);")

uses = "vk_texture_uses.h"
one(uses, "#pragma once", '#pragma once\n\n#include "vk_regular_buffer.h"')
one(uses, "struct TextureUseBatch {", dedent("""\
    typedef struct RegularBufferBatchUse {
        struct RegularBufferBatchUse *next;
        void *storage;
        VkRegularBufferStorage kind;
        VkBuffer buffer;
    } RegularBufferBatchUse;

    struct TextureUseBatch {"""))
one(uses, "    TextureSamplerUse *samplers;", "    TextureSamplerUse *samplers;\n    RegularBufferBatchUse *buffers;")
one(uses, "static void texture_native_uses_release(TextureUseBatch *batch) {", dedent("""\
    uint64_t vk_regular_buffer_execute_use(void *storage, VkRegularBufferStorage kind, VkBuffer buffer) {
        lock();
        TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
        if (!storage || !batch) rt_fatal("vk: regular buffer issued without recorded storage custody");
        RegularBufferBatchUse *use = batch->buffers;
        while (use && use->storage != storage) use = use->next;
        if (!use) {
            use = malloc(sizeof *use);
            if (!use) rt_fatal("vk: out of memory for regular buffer recording custody");
            vk_regular_buffer_storage_retain(storage, kind);
            *use = (RegularBufferBatchUse){.next = batch->buffers, .storage = storage, .kind = kind, .buffer = buffer};
            batch->buffers = use;
        }
        uint64_t part = batch->id;
        unlock();
        return part;
    }

    static void regular_buffer_batch_release(TextureUseBatch *batch) {
        int trace = batch->buffers && vk_regular_buffer_trace();
        for (RegularBufferBatchUse *use = batch->buffers; use;) {
            RegularBufferBatchUse *next = use->next;
            static unsigned traced;
            if (trace && traced++ < 512) {
                uint32_t disposition = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
                rt_log("resource-core regular-buffer retire scene=%llu part=%llu buffer=%p kind=%u disposition=%s",
                    (unsigned long long)batch->fence, (unsigned long long)batch->id, (void *)use->buffer,
                    (unsigned)use->kind, disposition == TEXTURE_BATCH_HANDED ? "completed" : "canceled");
            }
            vk_regular_buffer_storage_release(use->storage, use->kind);
            free(use);
            use = next;
        }
    }

    static void texture_native_uses_release(TextureUseBatch *batch) {
        regular_buffer_batch_release(batch);"""))

domain = "vk_pool_image_domain_observer.inc"
one(domain, '        source->address_mode = "uniform-slot";\n        if (slot >= 3',
    '        source->address_mode = "uniform-slot";\n'
    '        if (slot == 0 && word_in_range && descriptor->buffer.range == VK_C0_BYTES) {\n'
    '            const DrawCtx *cx = ex->dc;\n'
    '            const unsigned fragment = 1;\n'
    '            const uint8_t *bytes = NULL;\n'
    '            const EffectInputCapture *capture = effect_active_capture(ex, NVN_STAGE_FS);\n'
    '            VkDescriptorBufferInfo generated = {cx->B.c0_buf[fragment], cx->B.c0_off[fragment], VK_C0_BYTES};\n'
    '            if (capture && capture->c0_ready && (capture->uniforms & 1) &&\n'
    '                    pool_domain_same_buffer(capture->uniform[0], descriptor->buffer))\n'
    '                bytes = capture->c0;\n'
    '            else if (cx->B.c0_valid[fragment] && pool_domain_same_buffer(generated, descriptor->buffer))\n'
    '                bytes = cx->B.c0[fragment];\n'
    '            if (bytes) {\n'
    '                memcpy(&source->word, bytes + offset, sizeof source->word);\n'
    '                source->address_mode = "generated-bank";\n'
    '                source->result = "selected-generated-c0";\n'
    '                source->available = 1;\n'
    '                return;\n'
    '            }\n'
    '        }\n'
    '        if (slot >= 3')

for file in private:
    save(file, (root / file).read_text(encoding="utf-8"))
(root / "lane.json").write_text(json.dumps({
    "files": ["runtime/" + file for file in sorted(changes.union(private))],
    "layout_changes": False,
}, indent=2) + "\n", encoding="utf-8")
