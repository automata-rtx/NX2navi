// Observation only. The existing selected image and native effect facts remain authoritative.
#include "submission_output.h"

enum { SO_SCENES = 48, SO_WRITERS = 4096, SO_EDGES = 256 };
enum { SO_ATTACHMENT = 1, SO_STORAGE };
enum { SO_PHYSICAL = 1, SO_PLANE, SO_LAST_EFFECT };

typedef struct {
    SubmissionFixtureToken token;
    uint64_t fence, owner_bind_ns, linked_bind_ns, named_bind_ns, indirect_bind_ns, inspect_ns;
    uint32_t draws, owner_draws, workers, unsupported, inspected, linked, first, lost;
    uint32_t named_unknown, indirect_unknown, owner_named, owner_indirect;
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
static _Thread_local struct {
    RcRegistryPosition cut;
    uint64_t ns, named_ns;
    unsigned path, named, indirect;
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

void submission_output_scene(SubmissionFixtureToken token, uint64_t fence) {
    if (!token.guest_submit || token.window >= 2 || !fence) return;
    plat_mutex_lock(&sub_output_lock);
    unsigned n = sub_output_scenes;
    if (n < SO_SCENES && (!n || sub_output_scene_data[n - 1].fence < fence)) {
        // A replay with no original guest token between selected submissions breaks first-use coverage.
        if (n && token.window == sub_output_scene_data[n - 1].token.window &&
            fence != sub_output_scene_data[n - 1].fence + 1) ++sub_output_gap[token.window];
        sub_output_scene_data[n] = (SubOutputScene){.token = token, .fence = fence};
        if (!n) __atomic_store_n(&sub_output_first_fence, fence, __ATOMIC_RELAXED);
        __atomic_store_n(&sub_output_last_fence, fence, __ATOMIC_RELAXED);
        __atomic_store_n(&sub_output_scenes, n + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&sub_output_active, 1, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&sub_output_lock);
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

static int sub_output_member(VkExec *ex, unsigned scene, RcRegistryPosition at, const VkPipeBinding *binding,
                             unsigned element, unsigned index) {
    const DrawCtx *draw = ex->dc;
    const unsigned stage = (unsigned)nvn_stage_of(binding->stage);
    const int slot = binding->res->slot + (int)element;
    if (stage >= 8 || slot < 0 || slot >= 128) return -1;
    const uint64_t handle = ex->tex[stage][slot];
    const VkImage image = draw->bind_images[index];
    const VkDescriptorImageInfo *actual = &draw->ordered_bound_desc[index].image;
    if (!handle || !image || !actual->imageView) return 0;
    const int id = NVN_HANDLE_TEX(handle);
    uint64_t address, size, token;
    if (!vk_texture_effect_range(id, &address, &size, &token)) return -1;
    if (!nvn_gpu_only(address) || !nvn_gpu_only(address + size - 1)) return 0;

    VkTransferPlaneFact fact = {0};
    vk_texture_transfer_fact(image, at, ex->fence, &fact);
    RcRegistryPosition output;
    const unsigned proof = sub_output_proof(&fact, &output);
    if (!fact.birth || !output.scene || rc_registry_position_compare(output, at) >= 0) return -1;
    const unsigned writer_scene = sub_output_find_scene(output.scene);
    if (writer_scene == SO_SCENES ||
        sub_output_scene_data[writer_scene].token.window != sub_output_scene_data[scene].token.window) return -1;
    RcInterval canonical;
    uint32_t count = 0;
    if (mem_backing_project(address, size, &canonical, 1, &count) != RC_BACKING_OK || count != 1 ||
        canonical.address != address || canonical.range.size != size) return -1;
    ViewKey key = {0};
    vk_texture_lock();
    const ViewNode *view = views_by_image.klen ? nvn_hm_get(&views_by_image, &image) : NULL;
    while (view && view->view != actual->imageView) view = view->next;
    if (view && vk_texture_slot_token(id) == token) key = view->k;
    vk_texture_unlock();
    if (!key.image || !key.levels || !key.layers) return -1;

    plat_mutex_lock(&sub_output_lock);
    const SubOutputWriter written = sub_output_writers[sub_output_writer_bucket(image)];
    if (written.image != image || written.at.scene != output.scene ||
        (written.at.ordinal | 1) != (output.ordinal | 1) || written.address != address ||
        (written.size && written.size != size)) {
        plat_mutex_unlock(&sub_output_lock);
        return -1;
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
                    unknown += result < 0;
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
    s->named_unknown += named;
    s->indirect_unknown += indirect;
    if (owner) {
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
        // Invalid input discards this scene and prevents later edges from citing it.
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
