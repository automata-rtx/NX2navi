#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fresh_deps.h"

enum { VK_NULL_HANDLE = 0, VK_PIPELINE_BIND_POINT_GRAPHICS = 1, VK_POOL_KINDS = 16,
       INDIRECT_IMAGE_KINDS = (1 << 2) | (1 << 3), VK_PIPE_POOL_INDIRECT = 1 << 29,
       VK_POOL_TEX = 128, INDIRECT_ROOT_COUNT = 4, INDIRECT_ROOT_WORDS = 16, INDIRECT_PAGE_SIZE = 4,
       POOL_LOG = 32, INDIRECT_REBASE_LIMIT = 16, TABLE_PREFIX_IDLE = 0, TABLE_PREFIX_READY = 1,
       RC_GUEST_COMPATIBILITY_BACKING = 1, VK_TEXTURE_SAMPLE_DEFERRED = 2, VK_CPU_SAMPLE_CANCELED = 4,
       VK_TEXTURE_TABLE_BUDGET = 1, TEXTURE_BATCH_HANDED = 2, TABLE_DEADLINE_SCENE, TABLE_DEADLINE_BACKWARDS,
       TABLE_DEADLINE_DUE, CAD_DIRTY_FRONTIER_ROWS, CAD_DIRTY_WATCH_ROWS, CAD_DIRTY_RETRY_ROWS,
       CAD_INDIRECT_ADMITTED, CAD_INDIRECT_DRIVER_WRITES, CAD_INDIRECT_PREFIX_OR_UNREADY, CAD_INDIRECT_FALLBACK };

typedef uint64_t VkDescriptorSet;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t backing, offset, size; } RcSourceRange;
typedef struct { uint64_t authority, content_end, schedule_end; } RcRegistryJournalWindow;
typedef struct { uint64_t revision; } Policy;
typedef struct { uint64_t incarnation, revision; unsigned refs; } Authored;
typedef struct { unsigned refs; } Compatibility;
typedef struct { Authored *authored; Compatibility *compatibility; Policy policy; } SamplerSelection;
typedef struct { uint64_t generation, pool_id, version, policy; unsigned users; } VkSamplerSetLease;
typedef struct { uint64_t pool, publication, view; unsigned refs; int current; } Cut;
typedef struct { VkSamplerSetLease lease; Cut *cut; unsigned kinds, marked; uint64_t image_cursor, image_lineage; } IndirectRoot;
typedef struct { void *unused; } TextureImagePublication;
typedef struct TextureSamplerUse {
    VkSamplerSetLease *lease;
    const TextureImagePublication *sealed_images;
    struct TextureSamplerUse *next;
} TextureSamplerUse;
typedef struct { uint64_t id, fence; unsigned handover; TextureSamplerUse *samplers; } TextureUseBatch;
typedef struct { uint64_t unused; } TextureTableIssued, SamplerIssued;
typedef struct { uint32_t pool, bind_point; uint64_t layout; } VkPipeInfo;
typedef struct { uint64_t serial; } Program;
typedef struct {
    const VkPipeInfo *indirect_pipe_info;
    uint64_t indirect_pipe_use, indirect_pipeline;
    int table_retry, table_prefix, flat3d_pool_ready, cpu_sample_canceled;
    void *table_prefix_cut;
    RcRegistryPosition table_prefix_at, indirect_issue_at, indirect_spare_at;
    SamplerSelection table_retry_sampler;
    TextureTableIssued table_issue;
    SamplerIssued sampler_issue;
} DrawCtx;
typedef struct { DrawCtx *dc; Program *prog; uint64_t fence, cb, tex_pool; int nfbl; } VkExec;
typedef struct {
    uint64_t frame, creation_deadline;
    unsigned full, replay, prefix_delta, changed, wait_turn, failure, failed_cell;
} TextureTableRefresh;
typedef struct {
    FreshDeps *ranges;
    int exact;
    uint64_t images, content, schedule, byte_serial, mapping, protection, gpu_mapping, group_topology, group_authority;
} TextureTableWatch;
typedef struct {
    struct { unsigned count; unsigned ids[2]; } heap;
    RcRegistryPosition deadline;
} TextureTableFrontier;

static struct { uint64_t frames; } gfx_counters;
static struct {
    uint64_t frame, frame_ns, logn, unjournaled_images;
    unsigned wanted_reconcile, layout;
} PL;
static struct {
    IndirectRoot root[INDIRECT_ROOT_COUNT];
    unsigned current, sparse_seed_done, occupied_roots;
    uint64_t writes, root_stride, marks_stride, last_program, admitted, refused, released_roots;
    VkDescriptorSet set[2];
    uint32_t seed_wait[4];
} indirect_pool;
static struct {
    TextureTableWatch watch;
    TextureTableFrontier frontier;
    RcRegistryPosition position;
    Cut *cut;
    unsigned retries, backlog, installed, kinds, epoch;
    uint64_t projection_epoch, observation, sampled_retry_frame;
    uint64_t dirty[(VK_POOL_TEX + 63) / 64], pending[(VK_POOL_TEX + 63) / 64];
    unsigned retry[VK_POOL_TEX], compatibility_window[VK_POOL_TEX];
} named_table;
static struct { unsigned frontier[64]; } named_table_rechecks;
static unsigned named_table_frontier_reason, named_table_serial_rows, named_address_groups;
static unsigned named_table_planning, pool_mt, texture_lock;
static int route_cadence_on, pool_indirect_spare;
static uint64_t pool_ready_generation, pool_ready_authority;

static Cut cuts[2];
static Authored samplers[2];
static TextureUseBatch parts[5], *active_part;
static RcRegistryPosition position;
static RcRegistryJournalWindow journal;
static uint64_t mapping, protection, gpu, bytes, topology, image_serial, clock_ns, deadline_ns;
static uint64_t required_view, required_cut, generation_seed;
static unsigned tex_epoch, normal_calls, watch_calls, dirty_serviced, prepares, descriptor_writes;
static unsigned last_root, last_sampler, part_holds, pipeline_uses, reconcile_changed_shape;
static unsigned pending_range_change, shared_execution, turn_calls, needs_turn;
static RcSourceRange write_range;
static uint64_t recorded_view, recorded_generation, recorded_part;
static uint32_t source_node;

#define ROUTE_CALL(stage, ...) (__VA_ARGS__)
#define ROUTE_STAGE(local, stage) ((void)0)
static void rt_log(const char *format, ...) { (void)format; }
static _Noreturn void rt_fatal(const char *message, ...) { fprintf(stderr, "%s\n", message); abort(); }
static int rt_knob(const char *name, const char *fallback) { (void)name; (void)fallback; return 1; }
static void plat_mutex_lock(unsigned *lock) { assert(!*lock); *lock = 1; }
static void plat_mutex_unlock(unsigned *lock) { assert(*lock); *lock = 0; }
static void vk_texture_lock(void) { plat_mutex_lock(&texture_lock); }
static void vk_texture_unlock(void) { plat_mutex_unlock(&texture_lock); }
static void lock(void) { vk_texture_lock(); }
static void unlock(void) { vk_texture_unlock(); }
static uint64_t kern_now_ns(void) { return clock_ns; }
static uint64_t pool_creation_deadline(void) { return deadline_ns; }
static uint64_t vk_exec_recording_fence(void) { return position.scene; }
static int vk_exec_turn_due(void) { return 0; }
static RcRegistryPosition vk_exec_resource_position(void) { return position; }
static int rc_registry_position_valid(RcRegistryPosition p) { return p.scene && p.ordinal; }
static int rc_registry_position_compare(RcRegistryPosition a, RcRegistryPosition b) {
    if (a.scene != b.scene) return a.scene < b.scene ? -1 : 1;
    return (a.ordinal > b.ordinal) - (a.ordinal < b.ordinal);
}
static int rc_registry_position_open(void *registry, RcRegistryPosition at) { (void)registry; return rc_registry_position_valid(at); }
static int rc_range_valid(RcSourceRange r) { return r.backing && r.size && r.size <= UINT64_MAX - r.offset; }
static uint64_t mem_mapping_serial(void) { return mapping; }
static uint64_t mem_protection_serial(void) { return protection; }
static uint64_t vk_mem_dependency_serial(void) { return bytes; }
static uint64_t vk_native_effect_topology(void) { return topology; }
static int vk_native_effect_topology_current(uint64_t t) { return t == topology; }
static uint64_t vk_texture_table_source_serial_locked(void) { assert(texture_lock); return image_serial; }
static uint32_t vk_texture_epoch(void) { return tex_epoch; }
static void *rc_registry_runtime(void) { return NULL; }
static uint64_t rc_registry_authority_epoch(const void *r) { (void)r; return journal.authority; }
static void rc_registry_journal_window_begin(void *r, uint64_t a, uint64_t b, uint64_t c, RcRegistryJournalWindow *out) {
    (void)r; (void)a; (void)b; (void)c;
    *out = journal;
}
static int update_cursor(uint64_t *cursor, uint64_t event, void (*change)(uint32_t, uint32_t, void *), void *ctx) {
    if (*cursor != event) change(0, 0, ctx);
    *cursor = event;
    return 1;
}
static int mem_mapping_events(uint64_t *cursor, void (*change)(uint32_t, uint32_t, void *), void *ctx) {
    return update_cursor(cursor, mapping, change, ctx);
}
static int mem_protection_events(uint64_t *cursor, void (*change)(uint32_t, uint32_t, void *), void *ctx) {
    return update_cursor(cursor, protection, change, ctx);
}
static int vk_texture_table_gpu_mapping_events(uint64_t *cursor, void (*change)(uint32_t, uint32_t, void *), void *ctx) {
    return update_cursor(cursor, gpu, change, ctx);
}
static void route_cadence_add(unsigned event, uint64_t amount) { (void)event; (void)amount; }
static void named_table_recheck_frame(uint64_t frame) { (void)frame; }
static int vk_exec_shared(void) { return shared_execution; }
static int table_reuse_census_on(void) { return 0; }
static int vk_texture_table_cut_current_locked(Cut *cut) { assert(texture_lock); return cut && cut->current; }
static uint64_t vk_texture_table_cut_pool(Cut *cut) { return cut->pool; }
static uint64_t vk_texture_table_cut_publication(Cut *cut) { return cut->publication; }
static void vk_texture_table_cut_release_locked(Cut *cut) { assert(texture_lock && cut->refs); --cut->refs; }
static struct { uint64_t incarnation; } nvn_texture_pool_publication_identity(uint64_t pool) {
    return (typeof(nvn_texture_pool_publication_identity(pool))){pool};
}
static Policy vk_sampler_publication_policy_locked(void) { return (Policy){7}; }
static int vk_sampler_publication_trace(void) { return 0; }
static SamplerSelection sampler_publication_capture(const VkExec *ex, int bind_point) {
    (void)ex;
    assert(bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS);
    ++samplers[last_sampler].refs;
    return (SamplerSelection){.authored = &samplers[last_sampler], .policy = {7}};
}
static void nvn_sampler_authored_release(Authored *a) { if (a) { assert(a->refs); --a->refs; } }
static void sampler_compatibility_release(Compatibility *s) { if (s) { assert(s->refs); --s->refs; } }
static void pipeline_recording_use(VkExec *ex, uint64_t pipeline) { assert(ex && pipeline == 9); ++pipeline_uses; }
static void bind_pipeline(VkExec *ex, int bind_point, uint64_t pipeline) { assert(ex && bind_point == 1 && pipeline == 71); }
static void indirect_report(uint64_t frame) { assert(frame == gfx_counters.frames); }
static void pool_note_load(unsigned backlog, uint64_t frame) { assert(backlog == named_table.backlog && frame == PL.frame); }
static int vk_pool_marks_enabled(void) { return 1; }
static void indirect_mark_harvest(unsigned root) { indirect_pool.root[root - 1].marked = 0; }
static void indirect_page_release(unsigned page) { assert(!page); }
static const uint32_t *indirect_root_map(unsigned root) { static uint32_t words[INDIRECT_ROOT_WORDS]; assert(root); return words; }
static RcRegistryPosition texture_table_frontier_deadline(const TextureTableFrontier *f, unsigned id) {
    assert(id == f->heap.ids[0]);
    /* Only the pinned frontier visitor may reveal the newly due head. */
    return f->deadline;
}
static void texture_table_frontier_visit(TextureTableFrontier *f, RcRegistryPosition from, RcRegistryPosition now,
                                         void (*dirty)(uint32_t, void *), void *context) {
    (void)from;
    if ((f->heap.count && rc_registry_position_compare(f->deadline, now) <= 0) || reconcile_changed_shape) {
        dirty(7, context);
        f->heap.count = 0;
        reconcile_changed_shape = 0;
        ++required_view;
    }
}
static void texture_table_watch_changes(TextureTableWatch *watch, uint32_t epoch, int changed) {
    assert(texture_lock && watch->ranges && epoch == tex_epoch);
    (void)changed;
    ++watch_calls;
    if (pending_range_change) {
        fresh_deps_mark_range(watch->ranges, 0x1180, 16);
        pending_range_change = 0;
    }
    watch->images = image_serial;
    watch->content = journal.content_end;
    watch->schedule = journal.schedule_end;
    watch->byte_serial = bytes;
    watch->mapping = mapping;
    watch->protection = protection;
    watch->gpu_mapping = gpu;
}
static int texture_table_precise_epoch(void) { return 1; }
static void vk_mem_gen_lock_shared(void) {}
static void vk_mem_gen_unlock_shared(void) {}
static void texture_table_watch_scene(TextureTableWatch *watch, uint32_t epoch) { (void)watch; (void)epoch; }
static int named_table_visit_write_ranges(void (*visit)(RcSourceRange, void *), void *ctx) {
    if (write_range.size) visit(write_range, ctx);
    return 1;
}
static void named_marks_collect(void) {
    assert(pool_mt);
}
static TextureUseBatch *texture_use_active(uint64_t fence, int create) {
    assert(texture_lock && active_part && active_part->fence == fence && create);
    return active_part;
}
static TextureUseBatch *texture_publication_use_locked(TextureImagePublication *pub, int create) {
    (void)pub; (void)create;
    rt_fatal("unexpected mutable image publication");
}
static void vkCmdBindDescriptorSets(uint64_t cb, int point, uint64_t layout, uint32_t set, unsigned count,
                                   const VkDescriptorSet *descriptor, uint32_t dynamic, const uint32_t *offsets) {
    assert(cb && point == 1 && layout == 24 && count == 1);
    if (set == 2) { assert(*descriptor == 52 && !dynamic && !offsets); return; }
    assert(set == 3 && *descriptor == 53 && dynamic == 2);
    unsigned root = offsets[0] / indirect_pool.root_stride;
    assert(root < INDIRECT_ROOT_COUNT && offsets[1] == root * indirect_pool.marks_stride);
    IndirectRoot *r = &indirect_pool.root[root];
    assert(r->lease.users && r->cut && r->lease.generation && active_part->samplers->lease == &r->lease);
    last_root = root + 1;
    recorded_view = r->cut->view;
    recorded_generation = r->lease.generation;
    recorded_part = active_part->id;
    part_holds = r->lease.users;
}

/* PRODUCTION_FNS */

static TextureTableRefresh named_table_prepare(VkExec *ex, const VkPipeInfo *info) {
    (void)info;
    assert(ex->fence == position.scene && named_table_planning);
    ++normal_calls;
    TextureTableRefresh refresh = {0};
    named_table_open_window(&refresh);
    if (needs_turn) { needs_turn = 0; refresh.wait_turn = 1; return refresh; }
    vk_texture_lock();
    named_table_watch_refresh(position, 1);
    assert(!named_table_serial_rows);
    named_table_schedule_pending(&refresh);
    unsigned dirty = !!(named_table.dirty[0] || named_table.dirty[1]);
    refresh.changed = dirty || named_table.cut != &cuts[required_cut] || named_table.epoch != tex_epoch;
    refresh.full = !named_table.installed;
    if (dirty) ++dirty_serviced;
    vk_texture_unlock();
    return refresh;
}
static void named_table_compare(TextureTableRefresh *refresh) { assert(refresh); }
static void vk_pool_set_layout(void) { PL.layout = 1; }
static int vk_texture_deferred_take(void) { return 0; }
static void vk_exec_turn(void) { assert(!named_table_planning); ++turn_calls; }
static unsigned indirect_prepare(TextureTableRefresh *refresh, const SamplerSelection *choice) {
    assert(texture_lock && choice->authored);
    ++prepares;
    const unsigned selected = indirect_pool.current;
    const IndirectRoot *prior = selected ? &indirect_pool.root[selected - 1] : NULL;
    if (prior && prior->cut == &cuts[required_cut] && prior->lease.version == choice->authored->revision &&
        prior->lease.pool_id == choice->authored->incarnation && indirect_history_complete(prior) &&
        !refresh->changed) return selected;
    for (unsigned i = 0; i < INDIRECT_ROOT_COUNT; ++i) {
        if (i + 1 == selected) continue;
        IndirectRoot *root = &indirect_pool.root[i];
        if (!root->lease.users) {
            if (root->lease.generation) indirect_root_release(i + 1);
            Cut *cut = &cuts[required_cut];
            ++cut->refs;
            cut->view = required_view;
            *root = (IndirectRoot){.lease = {.pool_id = choice->authored->incarnation, .version = choice->authored->revision,
                                      .policy = choice->policy.revision, .generation = ++generation_seed},
                .cut = cut, .kinds = INDIRECT_IMAGE_KINDS, .image_cursor = PL.logn, .image_lineage = PL.unjournaled_images};
            ++indirect_pool.occupied_roots;
            ++descriptor_writes;
            return i + 1;
        }
    }
    rt_fatal("headless fixture exhausted root slots");
}
static void named_table_install(VkExec *ex, int index, const TextureTableRefresh *refresh) {
    assert(ex && index == -1 && refresh && pool_mt && !texture_lock);
    named_table.installed = 1;
    if (named_table.cut != &cuts[required_cut]) ++named_table.projection_epoch;
    named_table.cut = &cuts[required_cut];
    named_table.position = position;
    named_table.epoch = tex_epoch;
    named_table.kinds = INDIRECT_IMAGE_KINDS;
    memset(named_table.dirty, 0, sizeof named_table.dirty);
    if (fresh_deps_dirty(named_table.watch.ranges, source_node)) fresh_deps_clean(named_table.watch.ranges, source_node);
    if (named_table.retries) named_table.sampled_retry_frame = gfx_counters.frames;
}

#include "named_pool_worker_reuse.inc"

/* POOL_PATHS */

enum Scenario {
    CLEAN_PARTS, UNRELATED_AUTHORITY, RANGE_DIRTY, AUTHORED_CUT, SAMPLER_CHANGE,
    RETIRED_SLOT_REUSED, DUE_FRONTIER, DUE_RETRY, RETRY_AFTER_BUDGET,
    WRITER_OVERLAP, UNRELATED_WRITER, SHARED_REPLAY, FRONTIER_DURING_WATCH, INJECTED_DIRTY_ROW,
    SCENARIOS
};

typedef struct {
    uint64_t root, view, generation, part, normal, watch, dirty, writes, admitted, turns;
    unsigned users;
} Result;

static VkPipeInfo main_pipe = {.pool = INDIRECT_IMAGE_KINDS, .bind_point = 1, .layout = 24};
static VkPipeInfo indirect_pipe = {.pool = INDIRECT_IMAGE_KINDS | VK_PIPE_POOL_INDIRECT, .bind_point = 1, .layout = 24};
static Program program = {.serial = 90};
static DrawCtx draw;
static VkExec exec;

static void reset(void) {
    memset(&named_table, 0, sizeof named_table);
    memset(&indirect_pool, 0, sizeof indirect_pool);
    memset(&PL, 0, sizeof PL);
    memset(parts, 0, sizeof parts);
    memset(&draw, 0, sizeof draw);
    gfx_counters.frames = 120;
    PL.layout = 1;
    indirect_pool.set[0] = 52;
    indirect_pool.set[1] = 53;
    indirect_pool.root_stride = 32;
    indirect_pool.marks_stride = 64;
    cuts[0] = (Cut){10, 1, 500, 0, 1};
    cuts[1] = (Cut){10, 2, 501, 0, 0};
    samplers[0] = (Authored){80, 1, 1};
    samplers[1] = (Authored){80, 2, 1};
    for (unsigned i = 0; i < 5; ++i) parts[i] = (TextureUseBatch){.id = 1 + i, .fence = 100};
    named_table.watch.ranges = fresh_deps_create(16, 12);
    assert(named_table.watch.ranges);
    named_table.watch.exact = 1;
    source_node = fresh_deps_add(named_table.watch.ranges, 8, 0x1100, 0x100);
    assert(source_node);
    fresh_deps_clean(named_table.watch.ranges, source_node);
    position = (RcRegistryPosition){100, 1};
    journal = (RcRegistryJournalWindow){.authority = 4, .content_end = 2, .schedule_end = 2};
    mapping = protection = gpu = bytes = topology = image_serial = tex_epoch = 1;
    clock_ns = 1000;
    deadline_ns = 2000;
    required_view = 500;
    required_cut = generation_seed = 0;
    normal_calls = watch_calls = dirty_serviced = prepares = descriptor_writes = 0;
    last_root = last_sampler = part_holds = pipeline_uses = reconcile_changed_shape = 0;
    pending_range_change = shared_execution = turn_calls = needs_turn = 0;
    write_range = (RcSourceRange){0};
    named_pool_seal = (NamedPoolReuseKey){0};
    draw = (DrawCtx){.indirect_pipe_info = &indirect_pipe, .indirect_pipeline = 71, .indirect_pipe_use = 9};
    exec = (VkExec){.dc = &draw, .prog = &program, .fence = 100, .cb = 1, .tex_pool = 10};
}

static Result bind_at(int candidate, unsigned part, uint64_t ordinal) {
    active_part = &parts[part];
    exec.cb = 1 + part;
    position.ordinal = ordinal;
    VkDescriptorSet result = candidate ? candidate_pool_sync(&exec, &main_pipe) : baseline_pool_sync(&exec, &main_pipe);
    assert(result == indirect_pool.set[0] && !pool_mt && !named_table_planning && !texture_lock);
    assert(!rc_registry_position_compare(draw.indirect_issue_at, position));
    assert(samplers[0].refs == 1 && samplers[1].refs == 1);
    return (Result){last_root, recorded_view, recorded_generation, recorded_part, normal_calls,
        watch_calls, dirty_serviced, descriptor_writes, indirect_pool.admitted, turn_calls, part_holds};
}

static Result run(enum Scenario scenario, int candidate) {
    reset();
    if (scenario == DUE_FRONTIER) {
        named_table.frontier.heap.count = 1;
        named_table.frontier.heap.ids[0] = 7;
        named_table.frontier.deadline = (RcRegistryPosition){100, 6};
    }
    Result initial = bind_at(candidate, 0, 2);
    Result seeded = bind_at(candidate, 0, 4);
    assert(!candidate || named_pool_seal.generation == seeded.generation);
    assert(initial.generation == seeded.generation && seeded.users == 1 && normal_calls == 2);
    assert(parts[0].samplers && !parts[0].samplers->next);
    switch (scenario) {
        case UNRELATED_AUTHORITY: ++journal.authority; ++journal.content_end; ++journal.schedule_end; break;
        case RANGE_DIRTY: ++journal.authority; ++journal.content_end; pending_range_change = 1; ++required_view; break;
        case AUTHORED_CUT: required_cut = 1; cuts[0].current = 0; cuts[1].current = 1; required_view = 501; break;
        case SAMPLER_CHANGE: last_sampler = 1; break;
        case RETIRED_SLOT_REUSED:
            texture_sampler_uses_release(&parts[0]);
            indirect_pool.current = 0;
            vk_texture_lock();
            indirect_pool_collect_locked();
            vk_texture_unlock();
            assert(!indirect_pool.root[seeded.root - 1].lease.generation && !cuts[0].refs);
            required_view = 503;
            break;
        case DUE_RETRY: case RETRY_AFTER_BUDGET:
            named_table.retries = named_table.backlog = 1;
            named_table.sampled_retry_frame = gfx_counters.frames;
            named_table.pending[0] = 1 << 7;
            named_table.retry[7] = VK_TEXTURE_TABLE_BUDGET;
            if (scenario == DUE_RETRY) ++required_view;
            else clock_ns = deadline_ns;
            break;
        case WRITER_OVERLAP: write_range = (RcSourceRange){1, 0x1190, 8}; break;
        case UNRELATED_WRITER: write_range = (RcSourceRange){1, 0x1700, 8}; break;
        case SHARED_REPLAY: shared_execution = 1; break;
        case FRONTIER_DURING_WATCH: ++journal.schedule_end; reconcile_changed_shape = 1; break;
        case INJECTED_DIRTY_ROW: named_table_dirty(7, NULL); ++required_view; break;
        default: break;
    }
    assert(!fresh_deps_dirty_count(named_table.watch.ranges));
    Result a = bind_at(candidate, 1, 6);
    assert(parts[1].samplers && !parts[1].samplers->next);
    Result b = bind_at(candidate, 2, 8);
    assert(parts[2].samplers && !parts[2].samplers->next);
    assert(a.part != b.part && a.part != seeded.part && b.part != seeded.part);
    VkSamplerSetLease *lease_a = parts[1].samplers->lease;
    VkSamplerSetLease *lease_b = parts[2].samplers->lease;
    unsigned after_a = lease_a->users;
    parts[1].handover = TEXTURE_BATCH_HANDED;
    texture_sampler_uses_release(&parts[1]);
    assert(lease_a->users == after_a - 1 && parts[2].samplers && lease_b->users);
    texture_sampler_uses_release(&parts[2]);
    texture_sampler_uses_release(&parts[0]);
    for (unsigned i = 0; i < INDIRECT_ROOT_COUNT; ++i) assert(!indirect_pool.root[i].lease.users);
    if (scenario == RETIRED_SLOT_REUSED) assert(a.root == seeded.root && a.generation != seeded.generation);
    fresh_deps_destroy(named_table.watch.ranges);
    assert(b.admitted == 4 && pipeline_uses == 4);
    return b;
}

int main(void) {
    static const char *names[SCENARIOS] = {
        "clean independent part leases", "unrelated registry authority", "registry dirty region",
        "authored cut change", "sampler revision change", "retired and reused physical slot",
        "due frontier", "due budget retry", "retry outside creation budget", "overlapping ordered write",
        "disjoint ordered write", "ordinary shared worker excluded", "frontier dirtied during watcher refresh",
        "injected dirty row with clean tracker"
    };
    unsigned required_failures = 0;
    for (enum Scenario s = 0; s < SCENARIOS; ++s) {
        const Result a = run(s, 0), b = run(s, 1);
        const int same = a.view == b.view && a.generation == b.generation && a.part == b.part &&
                         a.dirty == b.dirty && a.writes == b.writes && a.users == b.users;
        printf("%s %s view=%llu/%llu generation=%llu/%llu dirty=%llu/%llu normal=%llu/%llu watch=%llu/%llu\n",
               names[s], same ? "PASS" : "DIFFERENCE", (unsigned long long)a.view, (unsigned long long)b.view,
               (unsigned long long)a.generation, (unsigned long long)b.generation,
               (unsigned long long)a.dirty, (unsigned long long)b.dirty,
               (unsigned long long)a.normal, (unsigned long long)b.normal,
               (unsigned long long)a.watch, (unsigned long long)b.watch);
        if (!same && s != INJECTED_DIRTY_ROW && s != FRONTIER_DURING_WATCH) ++required_failures;
        if ((s == CLEAN_PARTS || s == UNRELATED_AUTHORITY || s == UNRELATED_WRITER) && b.normal != 2) ++required_failures;
        if ((s == RANGE_DIRTY || s == AUTHORED_CUT || s == SAMPLER_CHANGE || s == RETIRED_SLOT_REUSED ||
             s == DUE_FRONTIER || s == DUE_RETRY || s == WRITER_OVERLAP || s == SHARED_REPLAY) && b.normal < 3)
            ++required_failures;
    }
    return required_failures != 0;
}
