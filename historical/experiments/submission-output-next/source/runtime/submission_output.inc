// Observation only. The existing selected image and native effect facts remain authoritative.
#include "submission_output.h"

enum { SO_SCENES = 48, SO_WRITERS = 4096, SO_EDGES = 256, SO_MARK_ROWS = 128, SO_MARK_HITS = 192 };
enum {
    SO_RANGE = 1, SO_PRIOR_FACT, SO_OUTSIDE_WINDOW, SO_SCENE_GAP, SO_CANONICAL, SO_VIEW, SO_WRITER,
    SO_CPU_VISIBLE, SO_ABSENT, SO_REFUSALS
};
enum { SO_ATTACHMENT = 1, SO_STORAGE };
enum { SO_PHYSICAL = 1, SO_PLANE, SO_LAST_EFFECT };

typedef struct {
    SubmissionFixtureToken token;
    uint64_t fence, owner_bind_ns, linked_bind_ns, named_bind_ns, indirect_bind_ns, inspect_ns;
    uint32_t draws, owner_draws, workers, unsupported, inspected, linked, first, lost;
    uint32_t named_unknown, indirect_unknown, owner_named, owner_indirect;
    uint32_t mark_issues[3];
    uint32_t cpu_bound_draws, snapshot_ubo_draws;
    uint64_t direct_other_by_source[4];
    struct { uint64_t bind_ns; uint32_t members, draws; } refusal[SO_REFUSALS];
    int ended;
} SubOutputScene;
typedef struct {
    RcRegistryPosition at;
    VkImage image;
    uint64_t address, size;
    unsigned kind, opcode;
} SubOutputWriter;
typedef struct {
    unsigned reader, writer, opcode, kind, proof, fate;
    unsigned stage, set, binding, element, slot, feedback, layout, path;
    uint64_t read_op, write_op, birth, address, size, backing, offset, mapping, owner_bind_ns;
    ViewKey view;
} SubOutputEdge;

static PlatMutex sub_output_lock = PLAT_MUTEX_INIT;
static unsigned sub_output_scenes, sub_output_active;
static uint64_t sub_output_first_fence, sub_output_last_fence;
static SubOutputScene sub_output_scene_data[SO_SCENES];
static SubOutputWriter sub_output_writers[SO_WRITERS];
static SubOutputEdge sub_output_edges[SO_EDGES];
static unsigned sub_output_edge_count, sub_output_gap[2];
static struct { uint64_t fence; unsigned kind; } sub_output_gap_data[SO_SCENES];
static unsigned sub_output_gap_count, sub_output_mark_rows, sub_output_mark_hits;
static unsigned sub_output_mark_quota[2][3];
static uint64_t sub_output_mark_ns;
static _Thread_local struct {
    RcRegistryPosition cut;
    uint64_t ns, named_ns;
    unsigned path, named, indirect, cpu_bound, snapshot_ubo;
} sub_output_last_bind;

static unsigned sub_output_find_scene(uint64_t fence) {
    if (!__atomic_load_n(&sub_output_active, __ATOMIC_ACQUIRE) ||
        fence < __atomic_load_n(&sub_output_first_fence, __ATOMIC_RELAXED) ||
        fence > __atomic_load_n(&sub_output_last_fence, __ATOMIC_RELAXED)) return SO_SCENES;
    const unsigned n = __atomic_load_n(&sub_output_scenes, __ATOMIC_ACQUIRE);
    for (unsigned i = n; i; --i)
        if (sub_output_scene_data[i - 1].fence == fence) return i - 1;
    return SO_SCENES;
}

void submission_output_gap(uint64_t fence, unsigned kind) {
    if (!__atomic_load_n(&sub_output_active, __ATOMIC_ACQUIRE)) return;
    const uint64_t last = __atomic_load_n(&sub_output_last_fence, __ATOMIC_RELAXED);
    if (fence <= last || fence - last > SO_SCENES) return;
    plat_mutex_lock(&sub_output_lock);
    if (sub_output_gap_count < SO_SCENES &&
        (!sub_output_gap_count || sub_output_gap_data[sub_output_gap_count - 1].fence < fence))
        sub_output_gap_data[sub_output_gap_count++] = (typeof(*sub_output_gap_data)){fence, kind};
    plat_mutex_unlock(&sub_output_lock);
}

void submission_output_scene(SubmissionFixtureToken token, uint64_t fence) {
    if (!token.guest_submit || token.window >= 2 || !fence) return;
    plat_mutex_lock(&sub_output_lock);
    unsigned n = sub_output_scenes;
    if (n < SO_SCENES && (!n || sub_output_scene_data[n - 1].fence < fence)) {
        // A replay with no original guest token between selected submissions breaks first-use coverage.
        if (n && token.window == sub_output_scene_data[n - 1].token.window &&
            fence != sub_output_scene_data[n - 1].fence + 1) {
            ++sub_output_gap[token.window];
            const uint64_t previous = sub_output_scene_data[n - 1].fence;
            uint32_t known[4] = {0};
            for (unsigned i = 0; i < sub_output_gap_count; ++i) {
                const uint64_t at = sub_output_gap_data[i].fence;
                if (at > previous && at < fence) ++known[sub_output_gap_data[i].kind];
            }
            rt_log("submission output: gap window=%u previous=%llu next=%llu empty=%u held=%u replay=%u other=%llu",
                   token.window, (unsigned long long)previous, (unsigned long long)fence,
                   known[1], known[2], known[3], (unsigned long long)(fence - previous - 1 - known[1] - known[2] - known[3]));
        }
        sub_output_gap_count = 0;
        sub_output_scene_data[n] = (SubOutputScene){.token = token, .fence = fence};
        if (!n) __atomic_store_n(&sub_output_first_fence, fence, __ATOMIC_RELAXED);
        __atomic_store_n(&sub_output_last_fence, fence, __ATOMIC_RELAXED);
        __atomic_store_n(&sub_output_scenes, n + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&sub_output_active, 1, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&sub_output_lock);
}

void submission_mark_issue(SubmissionMarkScope *scope, RcRegistryPosition at, uint64_t fence, unsigned kind, int graphics) {
    if (!submission_fixture_enabled()) return;
    // The recording lease protects the in-flight scope from harvest and reuse.
    __atomic_add_fetch(&scope->issued, 1, __ATOMIC_RELAXED);
    const unsigned scene = sub_output_find_scene(fence);
    if (scene == SO_SCENES) return;
    plat_mutex_lock(&sub_output_lock);
    SubOutputScene *selected = &sub_output_scene_data[scene];
    if (!__atomic_load_n(&selected->ended, __ATOMIC_ACQUIRE)) {
        ++scope->selected;
        ++selected->mark_issues[kind];
        scope->windows |= 1u << selected->token.window;
        ++scope->by_window[selected->token.window];
        if (scope->selected == 1) {
            scope->guest = selected->token.guest_submit;
            scope->scene = selected->fence;
            scope->op = at.ordinal;
            scope->eligible = graphics && rc_registry_position_valid(at) && at.scene == selected->fence;
        }
    }
    plat_mutex_unlock(&sub_output_lock);
}

SubmissionMarkHarvest submission_mark_harvest_begin(SubmissionMarkScope *scope, unsigned kind,
                                                      uint64_t generation, int valid) {
    // Callers verified the recording lease is empty and serialized new adoption.
    const SubmissionMarkScope settled = *scope;
    *scope = (SubmissionMarkScope){0};
    if (!settled.selected) return (SubmissionMarkHarvest){0};
    const unsigned window = settled.windows & 1 ? 0 : 1;
    const unsigned id = __atomic_add_fetch(&sub_output_mark_rows, 1, __ATOMIC_RELAXED);
    if (__atomic_add_fetch(&sub_output_mark_quota[window][kind], 1, __ATOMIC_RELAXED) > SO_MARK_ROWS / 4)
        return (SubmissionMarkHarvest){0};
    return (SubmissionMarkHarvest){.scope = settled, .id = id, .generation = generation, .kind = kind,
                                  .valid = valid, .started = kern_now_ns()};
}

static unsigned sub_output_writer_bucket(VkImage image);
static int sub_output_contiguous(unsigned writer, unsigned reader);

static RcRegistryPosition submission_mark_prior(const SubmissionMarkHarvest *row, VkImage image,
                                                 const SubmissionMarkIdentity *who) {
    const RcRegistryPosition none = {0};
    if (!who->gpu_only || !row->scope.eligible || row->scope.issued != 1) return none;
    const RcRegistryPosition read = {row->scope.scene, row->scope.op};
    VkTransferPlaneFact fact = {0};
    // Query the exact original cut against completed native versions. The current plane/effect
    // fields can describe a later incarnation or a different subresource and aren't used here.
    vk_native_transfer_fact(image, read, (RcRegistryNativeRecording){0}, &fact);
    const RcRegistryPosition write = fact.physical_output;
    if (fact.birth != who->native_generation || !fact.physical_version || !fact.physical_completed ||
        !rc_registry_position_valid(write) || rc_registry_position_compare(write, read) >= 0) return none;
    const unsigned producer = sub_output_find_scene(write.scene), consumer = sub_output_find_scene(read.scene);
    if (producer >= SO_SCENES || consumer >= SO_SCENES ||
        sub_output_scene_data[producer].token.window != sub_output_scene_data[consumer].token.window ||
        !sub_output_contiguous(producer, consumer)) return none;
    plat_mutex_lock(&sub_output_lock);
    const SubOutputWriter writer = sub_output_writers[sub_output_writer_bucket(image)];
    plat_mutex_unlock(&sub_output_lock);
    if (writer.image != image || writer.at.scene != write.scene ||
        (writer.at.ordinal | 1) != (write.ordinal | 1) ||
        writer.address != who->address + RT_GPU_VA_BASE || writer.size != who->bytes) return none;
    return (RcRegistryPosition){write.scene, write.ordinal | 1};
}

void submission_mark_hit(SubmissionMarkHarvest *row, unsigned cell, unsigned family, VkImage image,
                         const SubmissionMarkIdentity *who) {
    ++row->events;
    if (!who->native_generation) return;
    ++row->identities;
    if (row->identities > 4 || __atomic_add_fetch(&sub_output_mark_hits, 1, __ATOMIC_RELAXED) > SO_MARK_HITS) return;
    const RcRegistryPosition write = submission_mark_prior(row, image, who);
    rt_log("submission output: mark_member id=%llu cell=%u family=%u native=%llu gpu_only=%u address=%llu bytes=%llu "
           "mapping=%llu format=%u view_type=%u aspect=%u first_level=%u levels=%u first_layer=%u layers=%u "
           "producer=%s writer_scene=%llu writer_op=%llu",
           (unsigned long long)row->id, cell, family, (unsigned long long)who->native_generation, who->gpu_only,
           (unsigned long long)who->address, (unsigned long long)who->bytes, (unsigned long long)who->mapping,
           who->format, who->view_type, who->aspect, who->first_level, who->levels, who->first_layer, who->layers,
           write.scene ? "completed_registry" : "unknown",
           (unsigned long long)write.scene, (unsigned long long)write.ordinal);
}

void submission_mark_harvest_end(const SubmissionMarkHarvest *row) {
    if (!row->id) return;
    const int sole = row->valid && row->scope.selected == 1 && row->scope.issued == 1 && row->scope.eligible;
    const uint64_t ns = kern_now_ns() - row->started;
    __atomic_add_fetch(&sub_output_mark_ns, ns, __ATOMIC_RELAXED);
    rt_log("submission output: mark id=%llu kind=%u generation=%llu windows=%u issued=%llu selected=%u selected0=%u selected1=%u "
           "first_guest=%llu first_scene=%llu first_op=%llu sole=%d valid=%u hits=%u identities=%u harvest_ns=%llu",
           (unsigned long long)row->id, row->kind, (unsigned long long)row->generation, row->scope.windows,
           (unsigned long long)row->scope.issued, row->scope.selected, row->scope.by_window[0], row->scope.by_window[1],
           (unsigned long long)row->scope.guest,
           (unsigned long long)row->scope.scene, (unsigned long long)row->scope.op, sole, row->valid,
           row->events, row->identities, (unsigned long long)ns);
}

typedef struct {
    RcRegistryPosition cut;
    uint64_t start, named_ns;
    unsigned path, named, indirect;
} SubOutputBind;
static SubOutputBind sub_output_bind_begin(const VkExec *ex) {
    if (sub_output_find_scene(ex->fence) == SO_SCENES) return (SubOutputBind){0};
    return (SubOutputBind){.cut = vk_exec_resource_position(), .start = kern_now_ns()};
}
static void sub_output_bind_end(SubOutputBind *bind) {
    if (!bind->start) return;
    const uint64_t ns = kern_now_ns() - bind->start;
    if (rc_registry_position_compare(sub_output_last_bind.cut, bind->cut))
        sub_output_last_bind = (typeof(sub_output_last_bind)){.cut = bind->cut};
    sub_output_last_bind.ns += ns;
    sub_output_last_bind.named_ns += bind->named_ns;
    sub_output_last_bind.path = bind->path;
    sub_output_last_bind.named = bind->named;
    sub_output_last_bind.indirect = bind->indirect;
}

static unsigned sub_output_writer_bucket(VkImage image) {
    uint64_t v = (uint64_t)(uintptr_t)image;
    return (unsigned)((v ^ (v >> 21)) * UINT64_C(0x9e3779b97f4a7c15) >> 52);
}
static void sub_output_writer(const VkExec *ex, VkImage image, uint64_t address, uint64_t size, unsigned kind) {
    const unsigned scene = sub_output_find_scene(ex->fence);
    if (scene == SO_SCENES || __atomic_load_n(&sub_output_scene_data[scene].ended, __ATOMIC_ACQUIRE) ||
        !image || !nvn_gpu_only(address) || !effect_current) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    if (!rc_registry_position_valid(at) || at.scene != ex->fence || at.scene != effect_current->position.scene ||
        at.ordinal + 1 != effect_current->position.ordinal) return;
    const unsigned bucket = sub_output_writer_bucket(image);
    plat_mutex_lock(&sub_output_lock);
    SubOutputWriter *writer = &sub_output_writers[bucket];
    if (!writer->image || rc_registry_position_compare(writer->at, at) <= 0)
        *writer = (SubOutputWriter){at, image, address, size, kind, effect_current->opcode};
    plat_mutex_unlock(&sub_output_lock);
}

static unsigned sub_output_proof(const VkTransferPlaneFact *f, RcRegistryPosition *writer) {
    unsigned proof = SO_LAST_EFFECT;
    *writer = f->last_effect;
    if (f->physical_version && (f->fate == 1 || f->fate == 3 || f->fate == 4)) {
        *writer = f->physical_output;
        proof = SO_PHYSICAL;
    } else if (!f->physical_version && f->plane_output.scene && (f->fate == 1 || f->fate == 3 || f->fate == 4)) {
        *writer = f->plane_output;
        proof = SO_PLANE;
    }
    return proof;
}

static int sub_output_contiguous(unsigned writer, unsigned reader) {
    if (writer > reader) return 0;
    for (unsigned i = writer; i < reader; ++i)
        if (sub_output_scene_data[i].fence + 1 != sub_output_scene_data[i + 1].fence ||
            __atomic_load_n(&sub_output_scene_data[i].ended, __ATOMIC_ACQUIRE) != 1) return 0;
    return 1;
}

static int sub_output_member(VkExec *ex, unsigned scene, RcRegistryPosition at, const VkPipeBinding *binding,
                             unsigned element, unsigned index) {
    const DrawCtx *draw = ex->dc;
    const unsigned stage = (unsigned)nvn_stage_of(binding->stage);
    const int slot = binding->res->slot + (int)element;
    if (stage >= 8 || slot < 0 || slot >= 128) return -SO_RANGE;
    const uint64_t handle = ex->tex[stage][slot];
    const VkImage image = draw->bind_images[index];
    const VkDescriptorImageInfo *actual = &draw->ordered_bound_desc[index].image;
    if (!handle || !image || !actual->imageView) return -SO_ABSENT;
    const int id = NVN_HANDLE_TEX(handle);
    uint64_t address, size, token;
    if (!vk_texture_effect_range(id, &address, &size, &token) || !size || size - 1 > UINT64_MAX - address)
        return -SO_RANGE;
    if (!nvn_gpu_only(address) && !nvn_gpu_only(address + size - 1)) return -SO_CPU_VISIBLE;
    if (!nvn_gpu_only(address) || !nvn_gpu_only(address + size - 1)) return -SO_RANGE;

    VkTransferPlaneFact fact = {0};
    vk_texture_transfer_fact(image, at, ex->fence, &fact);
    RcRegistryPosition output;
    const unsigned proof = sub_output_proof(&fact, &output);
    if (!fact.birth || !output.scene || rc_registry_position_compare(output, at) >= 0) return -SO_PRIOR_FACT;
    const unsigned writer_scene = sub_output_find_scene(output.scene);
    if (writer_scene == SO_SCENES ||
        sub_output_scene_data[writer_scene].token.window != sub_output_scene_data[scene].token.window) return -SO_OUTSIDE_WINDOW;
    if (!sub_output_contiguous(writer_scene, scene)) return -SO_SCENE_GAP;
    RcInterval canonical;
    uint32_t count = 0;
    if (mem_backing_project(address, size, &canonical, 1, &count) != RC_BACKING_OK || count != 1 ||
        canonical.address != address || canonical.range.size != size) return -SO_CANONICAL;
    ViewKey key = {0};
    vk_texture_lock();
    const ViewNode *view = views_by_image.klen ? nvn_hm_get(&views_by_image, &image) : NULL;
    while (view && view->view != actual->imageView) view = view->next;
    if (view && vk_texture_slot_token(id) == token) key = view->k;
    vk_texture_unlock();
    if (!key.image || !key.levels || !key.layers) return -SO_VIEW;

    plat_mutex_lock(&sub_output_lock);
    const SubOutputWriter written = sub_output_writers[sub_output_writer_bucket(image)];
    if (written.image != image || written.at.scene != output.scene ||
        (written.at.ordinal | 1) != (output.ordinal | 1) || written.address != address ||
        (written.size && written.size != size)) {
        plat_mutex_unlock(&sub_output_lock);
        return -SO_WRITER;
    }
    const int owner = submission_fixture_current().guest_submit == sub_output_scene_data[scene].token.guest_submit;
    const int timed = !rc_registry_position_compare(sub_output_last_bind.cut, at);
    const SubOutputEdge candidate = {
        .reader = scene, .writer = writer_scene, .opcode = written.opcode, .kind = written.kind,
        .proof = proof, .fate = fact.fate, .stage = stage, .set = binding->set,
        .binding = binding->binding, .element = element, .slot = (unsigned)slot, .feedback = in_fbl(ex, image),
        .layout = actual->imageLayout, .read_op = at.ordinal, .write_op = output.ordinal | 1,
        .path = timed ? sub_output_last_bind.path : 0,
        .owner_bind_ns = owner && timed ? sub_output_last_bind.ns : 0,
        .birth = fact.birth, .address = address - RT_GPU_VA_BASE, .size = size,
        .backing = canonical.range.backing, .offset = canonical.range.offset,
        .mapping = canonical.mapping, .view = key};
    for (unsigned i = 0; i < sub_output_edge_count; ++i) {
        const SubOutputEdge *edge = &sub_output_edges[i];
        if (edge->birth == fact.birth && edge->writer == writer_scene && edge->write_op == (output.ordinal | 1)) {
            if (edge->reader == scene && edge->read_op > at.ordinal) sub_output_edges[i] = candidate;
            plat_mutex_unlock(&sub_output_lock);
            return 1;
        }
    }
    if (sub_output_edge_count == SO_EDGES) {
        ++sub_output_scene_data[scene].lost;
        plat_mutex_unlock(&sub_output_lock);
        return 1;
    }
    sub_output_edges[sub_output_edge_count++] = candidate;
    ++sub_output_scene_data[scene].first;
    plat_mutex_unlock(&sub_output_lock);
    return 1;
}

static void sub_output_bound_source_issue(const VkExec *ex, RcRegistryPosition at) {
    if (!sub_output_last_bind.cut.scene || rc_registry_position_compare(sub_output_last_bind.cut, at) ||
        sub_output_find_scene(ex->fence) == SO_SCENES) return;
    const DrawCtx *draw = ex->dc;
    for (unsigned i = 0; i < draw->cpu_sample_count; ++i) {
        const CpuDrawSample *sample = &draw->cpu_samples[i];
        if (sample->bound && !rc_registry_position_compare(sample->read.position, at))
            sub_output_last_bind.cpu_bound = 1;
    }
    if (draw->regular_scope != ex || rc_registry_position_compare(draw->regular_position, at)) return;
    for (unsigned i = 0; i < draw->regular_count; ++i) {
        const VkRegularBufferRead *read = &draw->regular_reads[i];
        if (read->role == REGULAR_BUFFER_UBO && read->provider == REGULAR_BUFFER_SUBMIT_SNAPSHOT)
            sub_output_last_bind.snapshot_ubo = 1;
    }
}

static void sub_output_read_issued(VkExec *ex, unsigned scene, RcRegistryPosition at) {
    if (__atomic_load_n(&sub_output_scene_data[scene].ended, __ATOMIC_ACQUIRE)) return;
    const uint64_t began = kern_now_ns();
    const DrawCtx *draw = ex->dc;
    const VkPipeInfo *info = draw->ordered_bound_info;
    if (info && info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS) return;
    unsigned unsupported = !info || !draw->ordered_bound_desc || !effect_current || ex->tonemap_extent.width ||
        draw->mo_ovr_on || draw->mfb_stage || draw->sf_mvprev || vk_dlaa_swap_img ||
        !rc_registry_position_valid(at) || at.scene != effect_current->position.scene ||
        at.ordinal + 1 != effect_current->position.ordinal;
    unsigned members = 0, unknown = 0, linked = 0;
    unsigned rejected[SO_REFUSALS] = {0};
    if (!unsupported) {
        unsupported = info->pool != 0;
        for (unsigned i = 0, index = 0; i < info->n_bindings; ++i) {
            const VkPipeBinding *b = &info->bindings[i];
            const unsigned n = b->count ? b->count : 1;
            if (index > MAX_DESC || n > MAX_DESC - index) { unsupported = 1; break; }
            if (b->res && !b->res->pool && b->kind == GFX_RES_TEX &&
                (b->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER))
                for (unsigned k = 0; k < n; ++k) {
                    const int result = sub_output_member(ex, scene, at, b, k, index + k);
                    ++members;
                    if (result < 0) {
                        ++rejected[-result];
                        unknown += -result < SO_CPU_VISIBLE;
                    }
                    linked |= result > 0;
                }
            index += n;
        }
    }
    const int timed = !rc_registry_position_compare(sub_output_last_bind.cut, at);
    const uint64_t bind_ns = timed ? sub_output_last_bind.ns : 0;
    const uint64_t named_ns = timed ? sub_output_last_bind.named_ns : 0;
    const int named = timed && sub_output_last_bind.named;
    const int indirect = named && sub_output_last_bind.indirect;
    sub_output_last_bind.cut = (RcRegistryPosition){0};
    const int owner = submission_fixture_current().guest_submit == sub_output_scene_data[scene].token.guest_submit;
    plat_mutex_lock(&sub_output_lock);
    SubOutputScene *s = &sub_output_scene_data[scene];
    ++s->draws;
    s->owner_draws += owner;
    s->workers += !owner;
    s->unsupported += unsupported;
    s->inspected += members;
    s->linked += linked;
    s->lost += unknown;
    for (unsigned i = 1; i < SO_REFUSALS; ++i) {
        if (!rejected[i]) continue;
        s->refusal[i].members += rejected[i];
        ++s->refusal[i].draws;
        s->refusal[i].bind_ns += owner ? bind_ns : 0;
    }
    s->named_unknown += named;
    s->indirect_unknown += indirect;
    if (owner) {
        s->cpu_bound_draws += timed && sub_output_last_bind.cpu_bound;
        s->snapshot_ubo_draws += timed && sub_output_last_bind.snapshot_ubo;
        const unsigned source = timed ? sub_output_last_bind.cpu_bound | (sub_output_last_bind.snapshot_ubo << 1) : 0;
        s->direct_other_by_source[source] += bind_ns - (named ? named_ns : 0);
        s->owner_bind_ns += bind_ns;
        if (linked) s->linked_bind_ns += bind_ns;
        s->owner_named += named;
        s->owner_indirect += indirect;
        if (named) s->named_bind_ns += named_ns;
        if (indirect) s->indirect_bind_ns += named_ns;
        s->inspect_ns += kern_now_ns() - began;
    }
    plat_mutex_unlock(&sub_output_lock);
}

void submission_fixture_output_end(SubmissionFixtureToken token, uint64_t fence) {
    unsigned scene = sub_output_find_scene(fence);
    plat_mutex_lock(&sub_output_lock);
    if (scene == SO_SCENES || sub_output_scene_data[scene].token.guest_submit != token.guest_submit) {
        // An invalid issue or lifecycle discards this scene. Input digest limits alone do not.
        for (unsigned i = 0; i < sub_output_scenes; ++i)
            if (sub_output_scene_data[i].token.guest_submit == token.guest_submit) {
                scene = i;
                __atomic_store_n(&sub_output_scene_data[i].ended, 2, __ATOMIC_RELEASE);
                break;
            }
        if (token.window < 2) ++sub_output_gap[token.window];
        rt_log("submission output: missing guest=%llu window=%u", (unsigned long long)token.guest_submit, token.window);
        plat_mutex_unlock(&sub_output_lock);
        return;
    }
    SubOutputScene *s = &sub_output_scene_data[scene];
    __atomic_store_n(&s->ended, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < sub_output_edge_count; ++i) {
        const SubOutputEdge *e = &sub_output_edges[i];
        if (e->reader != scene) continue;
        const SubOutputScene *w = &sub_output_scene_data[e->writer];
        if (w->ended == 2) { ++s->lost; --s->first; continue; }
        rt_log("submission output: edge guest=%llu window=%u reader=%llu reader_app=%u reader_index=%u reader_op=%llu "
               "writer=%llu writer_app=%u writer_index=%u writer_op=%llu opcode=%u kind=%u proof=%u fate=%u "
               "first_tracked=1 first_closed=0 birth=%llu address=%llu bytes=%llu backing=%llu offset=%llu mapping=%llu "
               "stage=%u set=%u binding=%u element=%u slot=%u feedback=%u layout=%u path=%u format=%u view_type=%u "
               "aspect=%u level=%u levels=%u layer=%u layers=%u swizzle=%u owner_bind_ns=%llu values=unknown",
               (unsigned long long)token.guest_submit, token.window, (unsigned long long)s->fence, s->token.relative_app, s->token.in_frame,
               (unsigned long long)e->read_op, (unsigned long long)w->fence, w->token.relative_app, w->token.in_frame,
               (unsigned long long)e->write_op, e->opcode, e->kind, e->proof, e->fate,
               (unsigned long long)e->birth, (unsigned long long)e->address, (unsigned long long)e->size,
               (unsigned long long)e->backing, (unsigned long long)e->offset, (unsigned long long)e->mapping,
               e->stage, e->set, e->binding, e->element, e->slot, e->feedback, e->layout, e->path, (unsigned)e->view.format,
               (unsigned)e->view.type, e->view.aspect, e->view.level0, e->view.levels, e->view.layer0, e->view.layers,
               e->view.swz, (unsigned long long)e->owner_bind_ns);
    }
    for (unsigned i = 1; i < SO_REFUSALS; ++i) {
        if (!s->refusal[i].members) continue;
        rt_log("submission output: refusal guest=%llu window=%u reason=%u members=%u draws=%u bind_ns=%llu",
               (unsigned long long)token.guest_submit, token.window, i, s->refusal[i].members,
               s->refusal[i].draws, (unsigned long long)s->refusal[i].bind_ns);
    }
    rt_log("submission output: coverage guest=%llu window=%u set_issues=%u root_issues=%u harvested=%u mark_ns=%llu "
           "cpu_draws=%u snapshot_ubo_draws=%u direct_other_bind_ns=%llu cpu_neither_ns=%llu cpu_sample_ns=%llu "
           "cpu_uniform_ns=%llu cpu_both_ns=%llu",
           (unsigned long long)token.guest_submit, token.window, s->mark_issues[SUB_MARK_SET], s->mark_issues[SUB_MARK_ROOT],
           __atomic_load_n(&sub_output_mark_rows, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_load_n(&sub_output_mark_ns, __ATOMIC_RELAXED), s->cpu_bound_draws, s->snapshot_ubo_draws,
           (unsigned long long)(s->owner_bind_ns - s->named_bind_ns),
           (unsigned long long)s->direct_other_by_source[0], (unsigned long long)s->direct_other_by_source[1],
           (unsigned long long)s->direct_other_by_source[2], (unsigned long long)s->direct_other_by_source[3]);
    rt_log("submission output: total guest=%llu window=%u scene=%llu draws=%u owner_draws=%u workers=%u unsupported=%u "
           "inspected=%u linked=%u first=%u lost=%u gap=%u capped=%d owner_bind_ns=%llu linked_bind_ns=%llu "
           "named_unknown=%u indirect_unknown=%u owner_named=%u owner_indirect=%u named_bind_ns=%llu indirect_bind_ns=%llu "
           "owner_inspect_ns=%llu",
           (unsigned long long)token.guest_submit, token.window, (unsigned long long)s->fence, s->draws, s->owner_draws, s->workers,
           s->unsupported, s->inspected, s->linked, s->first, s->lost, sub_output_gap[token.window],
           sub_output_edge_count == SO_EDGES, (unsigned long long)s->owner_bind_ns, (unsigned long long)s->linked_bind_ns,
           s->named_unknown, s->indirect_unknown, s->owner_named, s->owner_indirect, (unsigned long long)s->named_bind_ns,
           (unsigned long long)s->indirect_bind_ns, (unsigned long long)s->inspect_ns);
    plat_mutex_unlock(&sub_output_lock);
}
