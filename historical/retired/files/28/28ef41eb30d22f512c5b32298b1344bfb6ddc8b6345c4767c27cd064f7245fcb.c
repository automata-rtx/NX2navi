#define REAL_FIXED_INDIRECT 1
#define REAL_HUD_SOURCE 1
#define REAL_BYTE_INDEX 0
#define REAL_UBO_MERGE 1
#define REAL_MESH_RMW 1
#define REAL_UBO_PASS_SPLIT 1
#define REAL_UBO_REOPEN_MATCH 1
#define REAL_UBO_REOPEN_ALLOWED 1
#define REAL_UBO_NATIVE_RECORD 1
#define REAL_VERTEX_INPUT 1
#define REAL_SCRATCH_FAILURE 1
#define REAL_SCRATCH_WAIT 1

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan.h>

enum { VK_FEEDBACK_OFF, VK_FEEDBACK_RESTART, VK_FEEDBACK_LAYOUT };
enum {
    NVN_FORMAT_R8 = 1, NVN_LOGIC_OP_COPY = 0, NVN_BLEND_EQUATION_ADD = 1,
    NVN_BLEND_FUNC_ZERO, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_SRC_ALPHA,
    NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA, NVN_BLEND_FUNC_SRC_COLOR, NVN_BLEND_FUNC_DST_COLOR
};
enum Coverage { REPLACE, SOURCE_OVER, MULTIPLY, MULTIPLY_PLUS_ALPHA, ADD_ALPHA };
typedef struct { int id; } GfxShader;
typedef struct { VkImage image; VkImageAspectFlags aspect; int fb_usage, fb_learned; } VkTexImage;
typedef struct {
    VkImage image;
    const VkTexImage *img;
    uint32_t level, base_layer, layers, width, height, samples, is3d;
    VkFormat format;
    VkImageViewType view_type;
    VkImageAspectFlags aspect;
    int32_t nvn_format;
    uint32_t scale, blocks;
    int exact_snapshot;
    VkImage bc_backing;
    uint64_t bc_address;
    uint32_t bc_level;
} VkExecTarget;
typedef struct {
    VkExecTarget color[8], depth;
    uint64_t fence;
    uint32_t pass_ncolor, pass_layers, fb_dirty, fbl_mask;
    int in_pass;
#if REAL_MESH_RMW
    VkCommandBuffer cb;
    unsigned recorded;
#endif
    VkExtent2D tonemap_extent;
} VkExec;
typedef struct { VkImage image; uint32_t l0, l1, a0, a1; } SubRange;
typedef struct {
    unsigned target, src_rgb, dst_rgb, src_a, dst_a, eq_rgb, eq_a;
} blend_st;
typedef struct {
    const GfxShader *fs;
    int32_t color_fmt[8];
    struct { unsigned mask; } chmask;
    struct { unsigned logic_op, blend_en; } color;
    blend_st blend[8];
} VkPipeState;
typedef struct { int feedback; } VkCtx;
static VkCtx C;
static const VkCtx *vk_ctx(void) { return &C; }
static struct { unsigned fb_draws, fb_restarts; } vk_exec_frame;
static struct {
    VkImage hud_target;
    uint64_t hl_at, presents;
    struct { uint32_t w, h; VkImageView view; } alpha;
} D;
static unsigned incomplete, begin_count, end_count;
static int tonemap_shape;
#if REAL_HUD_SOURCE
typedef struct {
    VkImage target;
    uint64_t turn;
    struct { uint32_t w,h; VkImageView view; } coverage;
    int alpha_seen;
} VkDlaaHudSource;
static VkDlaaHudSource hud_use;
static struct { VkDlaaHudSource *open; } hud_sources;
static void hud_group_record(const VkExec *ex, VkDlaaHudSource *use) { assert(ex&&use==&hud_use); }
#endif

static void vk_dlaa_hud_incomplete(void) { incomplete++; }
static int has_image(const VkImage *images, int n, VkImage image) {
    for (int i = 0; i < n; i++) if (images[i] == image) return 1;
    return 0;
}
static unsigned vk_pipeline_target_wmask(const VkPipeState *s, int i) {
    return (s->chmask.mask >> (4 * i)) & 15u;
}
static const GfxShader primary = {1}, coverage = {2};
static int variant_available;
static const GfxShader *variant_for(const GfxShader *fs, enum Coverage mode) {
    assert(fs == &primary && mode == REPLACE);
    return variant_available ? &coverage : NULL;
}

static uint32_t feedback_overlap(const VkExecTarget *color, const VkExecTarget *depth, uint32_t ncolor, const SubRange *r) {
    uint32_t m = 0;
    if (!r->image) return 0;
    for (uint32_t i = 0; i < 9; i++) {
        const VkExecTarget *t = i < 8 ? &color[i] : depth;
        if ((i < 8 && i >= ncolor) || t->image != r->image) continue;
        if (t->level < r->l0 || t->level >= r->l1) continue;
        if (!t->is3d && (t->base_layer + t->layers <= r->a0 || t->base_layer >= r->a1)) continue;
        m |= 1u << i;
    }
    return m;
}
static uint32_t attached_as(const VkExec *ex, const SubRange *r) {
    return feedback_overlap(ex->color, &ex->depth, ex->pass_ncolor, r);
}

static uint32_t pass_mask_from_recorder(const VkExec *ex, int tonemap) {

    VkImage want[9];
    VkImageAspectFlags wasp[9];
    int nwant = 0;
    uint32_t fbl = 0;
    // The output-sized tonemap binds private attachments. Its guest targets stay in GENERAL for the copy back.
    for (uint32_t i = 0; !tonemap && i < 9; i++) {
        const VkExecTarget *t = i < 8 ? &ex->color[i] : &ex->depth;
        if ((i < 8 && i >= ex->pass_ncolor) || !t->image || !t->img || !t->img->fb_learned) continue;
        fbl |= 1u << i;
        if (has_image(want, nwant, t->image)) continue;
        want[nwant] = t->image, wasp[nwant++] = i < 8 ? VK_IMAGE_ASPECT_COLOR_BIT : t->img->aspect;
    }

    (void)wasp;
    return fbl;
}

static SubRange selected[4];
static unsigned nselected;
static uint32_t feedback_scan(VkExec *ex, const GfxShader *fs) {
    assert(fs);
    uint32_t mask = 0;
    for (unsigned i = 0; i < nselected; i++) mask |= attached_as(ex, &selected[i]);
    return mask;
}
static void vk_exec_pass_end(VkExec *ex) {
    assert(ex->in_pass);
    ex->in_pass = 0;
    end_count++;
}
static void vk_exec_pass_begin(VkExec *ex) {
    assert(!ex->in_pass);
    ex->in_pass = 1;
    ex->fbl_mask = pass_mask_from_recorder(ex, tonemap_shape);
    ex->fb_dirty = 0;
    begin_count++;
}

typedef struct {
    uint32_t sampled, dirty, learn, layouts;
    int restart;
} GraphicsFeedback;

static const VkExecTarget *feedback_target(const VkExecTarget *color, const VkExecTarget *depth, uint32_t ncolor, uint32_t i) {
    if (i == 8) return depth;
    return i < ncolor ? &color[i] : NULL;
}

// An opening or restarted pass matches the layouts chosen at its real attachment boundary. Learning belongs to
// the image provider, so another attachment backed by that same provider also changes layout on the restart.
static uint32_t feedback_open_layouts(const VkExecTarget *color, const VkExecTarget *depth, uint32_t ncolor,
                                      uint32_t learn, int tonemap) {
    uint32_t layouts = 0;
    for (uint32_t i = 0; !tonemap && i < 9; i++) {
        const VkExecTarget *t = feedback_target(color, depth, ncolor, i);
        if (!t || !t->image || !t->img) continue;
        int learned = t->img->fb_learned;
        for (uint32_t slots = learn; slots && !learned; slots &= slots - 1)
            learned = feedback_target(color, depth, ncolor, (uint32_t)__builtin_ctz(slots))->img == t->img;
        if (learned) layouts |= 1u << i;
    }
    return layouts;
}

static GraphicsFeedback feedback_plan_shape(const VkExecTarget *color, const VkExecTarget *depth, uint32_t ncolor,
                                             uint32_t sampled, uint32_t dirty, uint32_t layouts, int reopen,
                                             int tonemap, int mode) {
    GraphicsFeedback plan = {0};
    if (mode == VK_FEEDBACK_OFF) return plan;
    plan.sampled = sampled;
    if (!reopen) {
        plan.dirty = sampled & dirty;
        plan.restart = (plan.dirty & ~(mode == VK_FEEDBACK_LAYOUT ? layouts : 0)) != 0;
    }
    if (mode == VK_FEEDBACK_LAYOUT) {
        if (plan.restart) {
            for (uint32_t i = 0; i < 9; i++) {
                const VkExecTarget *t = feedback_target(color, depth, ncolor, i);
                if ((plan.dirty >> i & 1) && t && t->img && t->img->fb_usage) plan.learn |= 1u << i;
            }
        }
        plan.layouts = reopen || plan.restart ? feedback_open_layouts(color, depth, ncolor, plan.learn, tonemap) : layouts;
    }
    return plan;
}

static GraphicsFeedback feedback_plan(const VkExec *ex, uint32_t sampled, int reopen, int tonemap, int mode) {
    return feedback_plan_shape(ex->color, &ex->depth, ex->pass_ncolor, sampled, ex->fb_dirty, ex->fbl_mask,
                               reopen, tonemap, mode);
}

static void feedback_apply(VkExec *ex, const GraphicsFeedback *plan, int reopen) {
    if (plan->dirty) vk_exec_frame.fb_draws++;
    if (!plan->restart) return;
    for (uint32_t slots = plan->learn; slots; slots &= slots - 1) {
        const VkExecTarget *t = feedback_target(ex->color, &ex->depth, ex->pass_ncolor, (uint32_t)__builtin_ctz(slots));
        ((VkTexImage *)t->img)->fb_learned = 1;
    }
    vk_exec_pass_end(ex);
    if (reopen) vk_exec_pass_begin(ex);
    vk_exec_frame.fb_restarts++;
}

// Compatibility draw preparation retains its current late lookup. Ordered draws keep the selected plan with the key.
static uint32_t feedback_prepare(VkExec *ex, const GfxShader *fs) {
    int mode = vk_ctx()->feedback;
    if (mode == VK_FEEDBACK_OFF || !fs || !ex->in_pass) return 0;
    GraphicsFeedback plan = feedback_plan(ex, feedback_scan(ex, fs), 0, ex->tonemap_extent.width != 0, mode);
    feedback_apply(ex, &plan, 1);
    return mode == VK_FEEDBACK_LAYOUT ? plan.sampled & ex->fbl_mask : 0;
}


static const VkExecTarget *hud_attachment_target(const VkDlaaHudSource *use, const VkExecTarget *colors,
    uint32_t count) {
    if (!use || !use->target || !use->coverage.view || use->turn != D.presents) return NULL;
    for (uint32_t i = 0; i < count; ++i) {
        const VkExecTarget *target = &colors[i];
        if (target->image == use->target && !target->level && !target->base_layer) return target;
    }
    return NULL;
}
int vk_dlaa_hud_attachment(const VkExec *ex, VkRenderingAttachmentInfo *a) {
    VkDlaaHudSource *use = hud_sources.open;
    const VkExecTarget *t = hud_attachment_target(use, ex->color, ex->pass_ncolor);
    if (!t) return 0;
    if (ex->pass_ncolor != 1 || ex->pass_layers != 1 || t->samples > 1 ||
        t->width != use->coverage.w || t->height != use->coverage.h) {
        vk_dlaa_hud_incomplete();
        return 0;
    }
    hud_group_record(ex, use);
    __atomic_store_n(&use->alpha_seen, 1, __ATOMIC_RELEASE);
    *a = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = use->coverage.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    return 1;
}
int vk_hud_alpha_pipeline(VkPipeState *s) {
    unsigned rgb = vk_pipeline_target_wmask(s, 0) & 7;
    s->color_fmt[1] = NVN_FORMAT_R8;
    s->chmask.mask &= ~0xf0u;
    if (!rgb || !s->fs) return 1;
    if (rgb != 7 || s->color.logic_op != NVN_LOGIC_OP_COPY) return 0;
    enum Coverage mode;
    blend_st b = s->blend[0];
    if (!(s->color.blend_en & 1)) mode = REPLACE;
    else if (b.eq_rgb != NVN_BLEND_EQUATION_ADD) return 0;
    else if (b.dst_rgb == NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA &&
             (b.src_rgb == NVN_BLEND_FUNC_SRC_ALPHA || b.src_rgb == NVN_BLEND_FUNC_ONE)) mode = SOURCE_OVER;
    else if (b.src_rgb == NVN_BLEND_FUNC_ONE && b.dst_rgb == NVN_BLEND_FUNC_ZERO) mode = REPLACE;
    else if (b.src_rgb == NVN_BLEND_FUNC_ZERO && b.dst_rgb == NVN_BLEND_FUNC_SRC_COLOR) mode = MULTIPLY;
    else if (b.src_rgb == NVN_BLEND_FUNC_DST_COLOR && b.dst_rgb == NVN_BLEND_FUNC_SRC_ALPHA) mode = MULTIPLY_PLUS_ALPHA;
    else if (b.src_rgb == NVN_BLEND_FUNC_SRC_ALPHA && b.dst_rgb == NVN_BLEND_FUNC_ONE) mode = ADD_ALPHA;
    else return 0;
    const GfxShader *variant = variant_for(s->fs, mode);
    if (!variant) return 0;
    s->fs = variant;
    s->chmask.mask |= 0x10;
    s->color.blend_en |= 2;
    s->blend[1] = (blend_st){1, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA,
                             NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA,
                             NVN_BLEND_EQUATION_ADD, NVN_BLEND_EQUATION_ADD};
    return 1;
}
typedef struct VkExecGraphicsPassShape {
    VkExecTarget color[8], depth;
    VkFormat pass_color[8], pass_depth, pass_stencil;
    int32_t pipe_color_fmt[8], pipe_depth_fmt;
    uint32_t pass_w, pass_h, pass_layers, pass_scale, pass_ncolor, pass_samples;
    int pass_noatt, in_pass;
    VkExtent2D tonemap_extent;
    int hud_alpha_attachment;
    VkImage feedback_images[9];
    VkImageAspectFlags feedback_aspects[9];
    int feedback_count;
    uint32_t feedback_dirty;
    uint32_t fbl_mask;
} VkExecGraphicsPassShape;

typedef enum {
    VK_EXEC_GRAPHICS_READY, VK_EXEC_GRAPHICS_NEEDS_ORDERED, VK_EXEC_GRAPHICS_STOPPED,
    VK_EXEC_GRAPHICS_UNAVAILABLE, VK_EXEC_GRAPHICS_NOOP, VK_EXEC_GRAPHICS_COMPAT,
    VK_EXEC_GRAPHICS_INVALIDATED
} VkExecGraphicsResult;
typedef enum {
    VK_GRAPHICS_READY, VK_GRAPHICS_PENDING, VK_GRAPHICS_STOPPED, VK_GRAPHICS_TERMINAL
} VkGraphicsPipelineResult;
typedef enum { VK_SYNC_PROGRESS_COMPLETE, VK_SYNC_PROGRESS_STOPPED, VK_SYNC_PROGRESS_STOPPED_AFTER_CUT,
               VK_SYNC_PROGRESS_UNAVAILABLE } VkSyncProgressResult;
typedef struct { int pool; } VkPipeInfo;
typedef struct { const VkPipeInfo *info; VkPipeline pipeline; void *revision; } VkGraphicsPipelineUse;
typedef struct { const char *reason; int error; } VkGraphicsPipelineFailure;
typedef struct { int pending; } VkGraphicsPipelineWait;
#if REAL_UBO_PASS_SPLIT
typedef struct { uint64_t target_registration; } p_set_rt;
typedef struct {
    VkExecGraphicsPassShape shape;
    p_set_rt rt;
    uint64_t fence;
    int withheld;
    VkCommandBuffer hook_cb, barrier_cb;
} VkExecGraphicsPass;
typedef struct VkTextureAliasRead { int id; } VkTextureAliasRead;
typedef enum { VK_EXEC_GRAPHICS_PASS_READY, VK_EXEC_GRAPHICS_PASS_UNAVAILABLE } VkExecGraphicsPassResult;
#else
typedef struct { int withheld; } VkExecGraphicsPass;
#endif
#if REAL_UBO_MERGE
typedef struct { int current, native_count; } GraphicsUboMerge;
#endif
typedef struct {
    int placeholder;
#if REAL_BYTE_INDEX
    const p_draw_idx *widen_draw;
#endif
#if REAL_UBO_MERGE
    GraphicsUboMerge *ubo_merges;
    uint32_t ubo_merge_count;
#endif
} VkExecGraphicsScratch;
typedef struct { int placeholder; } VkExecPoolRequirement;
typedef struct { int buffer; uint64_t offset; } VkMemSpan;
typedef struct { int placeholder; } VkMemSpanCapture;
typedef struct { uint64_t ind; } p_draw_mesh_ind;
#if REAL_MESH_RMW
typedef struct { int *rmw; } SelectedStorageWriters;
static int selected_word, rmw_barriers;
static int vk_mem_native_rmw_word_order(const int *rmw, VkCommandBuffer cb) {
    assert(rmw == &selected_word && cb == (VkCommandBuffer)(uintptr_t)4);
    rmw_barriers++;
    return 1;
}
#endif
typedef struct { int selected; } RcVmaDependency;
typedef struct { int placeholder; } RcBudgetReadiness;
typedef struct { VkExec *ex; uint64_t bytes; } VkDrawScratchWaitContext;
typedef struct {
    VkPipeState state;
    VkGraphicsPipelineUse use;
    VkGraphicsPipelineWait *wait;
    VkExecGraphicsScratch *scratch;
    VkExecGraphicsPass *pass;
#if REAL_MESH_RMW
    SelectedStorageWriters *selected_writers;
#endif
#if REAL_UBO_PASS_SPLIT
    VkTextureAliasRead *attachment_seeds[8];
#endif
    const void *payload;
    uint64_t program_serial;
    uint32_t opcode;
    int activated, mesh, direct_mesh, hud_incomplete;
    GraphicsFeedback feedback;
    VkMemSpan indirect;
    VkMemSpanCapture *indirect_hold;
#if REAL_VERTEX_INPUT
    int exact_index, exact_indirect;
#endif
#if REAL_VERTEX_INPUT || REAL_BYTE_INDEX
    VkMemSpan index;
    VkMemSpanCapture *index_hold;
#endif
#if REAL_BYTE_INDEX
    int compatibility, byte_index_compat, byte_index_qualified;
#endif
    VkDeviceSize mesh_ring_offset;
} VkExecGraphicsDraw;
#if REAL_SCRATCH_FAILURE
struct VkExecPreparationFailure {
    int owner, reason, result, detail;
    uint32_t role, slot;
};
typedef struct VkExecPreparationFailure VkExecPreparationFailure;
typedef enum { VK_EXEC_PREPARATION_MAPPING, VK_EXEC_PREPARATION_PLACEMENT,
               VK_EXEC_PREPARATION_PRESSURE } VkExecPreparationReason;
enum { VK_EXEC_PREPARATION_SCRATCH = 3, VK_MUSE_IB = 1 };
static void vk_exec_graphics_failure_set(VkExecGraphicsDraw *draw, const VkExecPreparationFailure *cause) {
    assert(draw && cause->owner == VK_EXEC_PREPARATION_SCRATCH && cause->slot == UINT32_MAX);
}
#endif
enum { OP_DRAW_MESH_IND = 17, OP_DRAW_IDX, OP_DRAW_IDX_IND };
static int argument_probe, argument_current, input_records, mesh_records;
static VkMemSpanCapture argument_capture;
#define VK_MEM_USE(span) ((void)(span))
#define rt_log(...) ((void)0)

static int waits, prior_waits, builds, activations, writes, failed, grows, stop_requested, hard_requested;
static const VkPipeState *needed_state;
static VkGraphicsPipelineWait pending_pipeline;
static VkExecGraphicsScratch granted_scratch;
#if REAL_UBO_MERGE
static unsigned merge_checks, scratch_finishes;
static int graphics_ubo_merge_current(const VkExec *ex, const GraphicsUboMerge *merge) {
    assert(ex->fence == 7);
    merge_checks++;
    return merge->current;
}
static void vk_exec_draw_graphics_scratch_finish(VkExecGraphicsScratch **scratch) {
    assert(*scratch == &granted_scratch);
    (*scratch)->ubo_merges = NULL;
    (*scratch)->ubo_merge_count = 0;
    *scratch = NULL;
    scratch_finishes++;
}
#endif
#if REAL_UBO_NATIVE_RECORD
static int graphics_ubo_merge_record_native(VkExec *ex, VkExecGraphicsScratch *scratch) {
    assert(ex && !ex->in_pass && scratch == &granted_scratch && !writes && !activations);
    return 1;
}
#endif
#if REAL_UBO_PASS_SPLIT
static VkTextureAliasRead attachment_seed;
static VkExecGraphicsPass reopened;
static VkExecGraphicsPassShape reopen_shape;
static p_set_rt reopen_rt;
static int reopen_withheld;
static unsigned split_captures, split_cancels;
static const VkExecGraphicsPassShape *vk_exec_graphics_pass_shape(const VkExecGraphicsPass *pass) {
    return &pass->shape;
}
static int vk_exec_graphics_pass_current(const VkExec *ex, const VkExecGraphicsPass *pass) {
    return !pass->withheld && ex->fence == pass->fence && ex->in_pass == pass->shape.in_pass;
}
static VkExecGraphicsPassResult vk_exec_graphics_pass_capture_seeded(VkExec *ex, int allow_ordered,
    VkTextureAliasRead *seeds[8], VkExecGraphicsPass **out, void *failure) {
    assert(!failure);
    assert(!ex->in_pass && allow_ordered && seeds[0] == &attachment_seed && !*out);
    reopened = (VkExecGraphicsPass){.shape = reopen_shape, .rt = reopen_rt, .fence = ex->fence,
                                    .withheld = reopen_withheld};
    *out = &reopened;
    split_captures++;
    return VK_EXEC_GRAPHICS_PASS_READY;
}
static void vk_exec_graphics_pass_cancel(VkExecGraphicsPass **pass) {
    assert(*pass);
    *pass = NULL;
    split_cancels++;
}
#endif
static const VkPipeInfo fast_info = {0};
static int pool_on(void) { return 1; }
static int vk_sync_stopping(void) { return stop_requested; }
#if REAL_SCRATCH_WAIT
static int vk_exec_recording_failed(void) { return 0; }
#endif
static int vk_device_is_lost(void) { return 0; }
static void vk_device_lost_check(VkResult result, const char *what) { (void)result; (void)what; }
static VkSyncProgressResult vk_exec_graphics_progress_prepare(VkExec *ex, int (*prepare)(void *), void *context) {
    assert(ex->fence && !writes && !activations);
    return prepare(context) ? VK_SYNC_PROGRESS_COMPLETE : VK_SYNC_PROGRESS_STOPPED;
}
static VkGraphicsPipelineResult vk_pipeline_graphics_prepare(const VkPipeState *state, int allow_start,
    VkGraphicsPipelineWait **wait, VkGraphicsPipelineUse *use, VkGraphicsPipelineFailure *failure) {
    assert(state == needed_state && !writes && !activations);
    if (hard_requested) {
        failure->error = VK_ERROR_INITIALIZATION_FAILED;
        return VK_GRAPHICS_TERMINAL;
    }
    if (stop_requested) return VK_GRAPHICS_STOPPED;
    if (!allow_start) return VK_GRAPHICS_PENDING;
    if (waits < 2) {
        if (!*wait) builds++;
        *wait = &pending_pipeline;
        return VK_GRAPHICS_PENDING;
    }
    *wait = NULL;
    *use = (VkGraphicsPipelineUse){&fast_info, (VkPipeline)(uintptr_t)13, &pending_pipeline};
    return VK_GRAPHICS_READY;
}
static int vk_pipeline_graphics_wait(VkGraphicsPipelineWait *wait) {
    assert(wait == &pending_pipeline && !writes && !activations);
    waits++;
    return 1;
}
static VkResult vk_exec_draw_graphics_scratch_prepare(VkExec *ex, const VkPipeState *state, const VkPipeInfo *info,
    uint32_t opcode, const void *payload, int ordered, VkExecGraphicsScratch **out, uint64_t *bytes, RcVmaDependency *dep) {
    assert(ex->fence && state == needed_state && info == &fast_info && !opcode && payload && ordered && !*out && !writes);
    *bytes = 144;
    if (++grows < 3) {
        dep->selected = 1;
        return VK_NOT_READY;
    }
    *out = &granted_scratch;
    return VK_SUCCESS;
}
#if REAL_BYTE_INDEX
static VkExecGraphicsResult graphics_byte_index_select(VkExecGraphicsDraw *draw, const p_draw_idx *indices) {
    (void)draw; (void)indices;
    assert(0);  // The cold feedback test is nonindexed.
    return VK_EXEC_GRAPHICS_UNAVAILABLE;
}
static VkResult graphics_scratch_prepare_indexed(VkExec *ex, const VkPipeState *state, const VkPipeInfo *info,
    uint32_t opcode, const void *payload, const VkMemSpan *span, const VkMemSpanCapture *hold, int ordered,
    int legacy, VkExecGraphicsScratch **out, uint64_t *bytes, RcVmaDependency *dep, VkExecHostInputResult *source) {
    assert(span && !hold && !legacy);
    *source = VK_EXEC_HOST_INPUT_READY;
    return vk_exec_draw_graphics_scratch_prepare(ex, state, info, opcode, payload, ordered, out, bytes, dep);
}
#endif
static void resource_core_budget_readiness(int required, RcBudgetReadiness *out) { assert(required && out); }
static uint64_t vk_exec_draw_graphics_scratch_prior_useful(VkExec *ex, uint64_t bytes,
    const RcVmaDependency *dep, const RcBudgetReadiness *now) {
    assert(ex->fence && bytes == 144 && dep->selected && now);
    return (uint64_t)grows;
}
static uint64_t vk_sync_fence_done(void) { return 0; }
static VkSyncProgressResult vk_sync_progress_wait_prior(uint64_t older) {
    assert(older == (uint64_t)++prior_waits && !writes);
    return VK_SYNC_PROGRESS_COMPLETE;
}
static int vk_exec_draw_graphics_scratch_spare_ready(void *context) { (void)context; return 0; }
static VkSyncProgressResult vk_sync_progress_wait_capacity(const RcVmaDependency *dep,
    int (*ready)(void *), void *context) { (void)dep; (void)ready; (void)context; assert(0); return VK_SYNC_PROGRESS_UNAVAILABLE; }
static void vk_exec_required_graphics_unavailable(VkExec *ex, uint32_t opcode, const char *why) {
    assert(ex && (!opcode || argument_probe) && why);
    failed++;
}
static int vk_exec_graphics_pass_activate(VkExec *ex, VkExecGraphicsPass *pass) {
    assert(pass && !writes);
    if (pass->withheld) return 0;
    ex->in_pass = 1;
    activations++;
    return 1;
}
#if REAL_VERTEX_INPUT
static int graphics_vertices_record(VkExec *ex,VkExecGraphicsDraw *draw) { assert(ex&&draw);return 1; }
static int vk_mem_span_record_input(const VkMemSpanCapture *hold,const VkMemSpan *span) {
    assert(argument_probe&&hold==&argument_capture&&span->buffer==80&&!input_records);
    return argument_current;
}
static void vk_exec_record_native_input_provider(VkExec *ex,VkMemSpanCapture **hold) {
    assert(ex->fence&&argument_probe&&*hold==&argument_capture&&argument_current);
    *hold=NULL;input_records++;
}
#endif
static int graphics_argument_use(VkExec *ex, uint32_t opcode, uint64_t addr, uint64_t bytes,
                                 VkMemSpan *span, VkMemSpanCapture **hold) {
    (void)ex; (void)opcode; (void)addr; (void)bytes; (void)span; (void)hold;
    assert(0);
    return 0;
}
static int mesh_ring_entry(VkExec *ex, const p_draw_mesh_ind *d, const VkMemSpan *span, VkDeviceSize *offset) {
    assert(ex->fence&&argument_probe&&d&&span->buffer==80&&input_records==1);
    *offset=48;mesh_records++;return 1;
}
static int graphics_record_state(VkExec *ex, const VkPipeState *state, VkPipeline pipeline, const VkPipeInfo *info,
    uint32_t feedback, int mesh, int fb, int direct_mesh, VkExecPoolRequirement *req, VkExecGraphicsDraw *draw) {
    assert(ex->in_pass && state == needed_state && info == &fast_info && pipeline == (VkPipeline)(uintptr_t)13);
    assert(!feedback && (!mesh || argument_probe) && !fb && !direct_mesh && !req && draw->scratch == &granted_scratch);
    assert(draw->activated && !writes);
    writes++;
    return 1;
}

static int target_same(const VkExecTarget *a, const VkExecTarget *b) {
    return a->image == b->image && (!a->image ||
        (a->format == b->format && a->view_type == b->view_type && a->aspect == b->aspect &&
         a->level == b->level && a->base_layer == b->base_layer && a->layers == b->layers &&
         a->width == b->width && a->height == b->height && a->samples == b->samples &&
         a->scale == b->scale && a->nvn_format == b->nvn_format && a->blocks == b->blocks && a->is3d == b->is3d &&
         a->bc_backing == b->bc_backing && a->bc_address == b->bc_address && a->bc_level == b->bc_level));
}
int vk_exec_graphics_pass_reopen_match(const VkExecGraphicsPass *before, const VkExecGraphicsPass *after) {
    if (!before || !after || before->fence != after->fence || memcmp(&before->rt, &after->rt, sizeof before->rt))
        return 0;
    const VkExecGraphicsPassShape *a = &before->shape, *b = &after->shape;
    if (!a->in_pass || b->in_pass ||
        memcmp(a->pass_color, b->pass_color, sizeof a->pass_color) || a->pass_depth != b->pass_depth ||
        a->pass_stencil != b->pass_stencil || memcmp(a->pipe_color_fmt, b->pipe_color_fmt, sizeof a->pipe_color_fmt) ||
        a->pipe_depth_fmt != b->pipe_depth_fmt || a->pass_w != b->pass_w || a->pass_h != b->pass_h ||
        a->pass_layers != b->pass_layers || a->pass_scale != b->pass_scale || a->pass_ncolor != b->pass_ncolor ||
        a->pass_samples != b->pass_samples || a->pass_noatt != b->pass_noatt ||
        a->tonemap_extent.width != b->tonemap_extent.width || a->tonemap_extent.height != b->tonemap_extent.height ||
        a->hud_alpha_attachment != b->hud_alpha_attachment || a->feedback_count != b->feedback_count ||
        a->fbl_mask != b->fbl_mask || memcmp(a->feedback_images, b->feedback_images, sizeof a->feedback_images) ||
        memcmp(a->feedback_aspects, b->feedback_aspects, sizeof a->feedback_aspects)) return 0;
    for (unsigned i = 0; i < 8; ++i)
        if (!target_same(&a->color[i], &b->color[i]) || a->color[i].exact_snapshot != b->color[i].exact_snapshot)
            return 0;
    return target_same(&a->depth, &b->depth) && a->depth.exact_snapshot == b->depth.exact_snapshot;
}
int vk_exec_graphics_pass_reopen_allowed(const VkExecGraphicsPass *pass) {
    return pass && pass->shape.in_pass && !pass->hook_cb && !pass->barrier_cb &&
        !pass->shape.tonemap_extent.width && !pass->shape.tonemap_extent.height &&
        !pass->shape.hud_alpha_attachment;
}
typedef struct {
    VkExecGraphicsDraw *draw;
    VkGraphicsPipelineResult result;
    VkGraphicsPipelineFailure failure;
} GraphicsCompiler;

static int graphics_pipeline_parked(void *opaque) {
    GraphicsCompiler *compiler = opaque;
    VkExecGraphicsDraw *draw = compiler->draw;
    do {
        compiler->result = vk_pipeline_graphics_prepare(&draw->state, 1, &draw->wait, &draw->use, &compiler->failure);
        if (compiler->result != VK_GRAPHICS_PENDING) return compiler->result != VK_GRAPHICS_STOPPED;
    } while (draw->wait && vk_pipeline_graphics_wait(draw->wait));
    compiler->result = VK_GRAPHICS_STOPPED;
    return 0;
}

static VkExecGraphicsResult graphics_pipeline_ready(VkExec *ex, VkExecGraphicsDraw *draw, int ordered) {
    if (draw->use.revision) return VK_EXEC_GRAPHICS_READY;
    GraphicsCompiler compiler = {.draw = draw};
    compiler.result = vk_pipeline_graphics_prepare(&draw->state, 0, &draw->wait, &draw->use, &compiler.failure);
    if (compiler.result == VK_GRAPHICS_PENDING) {
        if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
        VkSyncProgressResult progress = vk_exec_graphics_progress_prepare(ex, graphics_pipeline_parked, &compiler);
        if (progress != VK_SYNC_PROGRESS_COMPLETE) {
            if (progress == VK_SYNC_PROGRESS_UNAVAILABLE)
                rt_log("vk: required graphics pipeline cannot park: op %u program %llu", draw->opcode,
                       (unsigned long long)draw->program_serial);
            return progress == VK_SYNC_PROGRESS_UNAVAILABLE ? VK_EXEC_GRAPHICS_UNAVAILABLE : VK_EXEC_GRAPHICS_STOPPED;
        }
    }
    if (compiler.result == VK_GRAPHICS_READY)
        return draw->use.info->pool && !pool_on() ? VK_EXEC_GRAPHICS_NOOP : VK_EXEC_GRAPHICS_READY;
    if (compiler.result == VK_GRAPHICS_STOPPED) return VK_EXEC_GRAPHICS_STOPPED;
    rt_log("vk: required graphics pipeline preparation failed for program %llu, op %u (%s, VkResult %d)",
        (unsigned long long)draw->program_serial, draw->opcode,
        compiler.failure.reason ? compiler.failure.reason : "unsupported pipeline", compiler.failure.error);
    return VK_EXEC_GRAPHICS_UNAVAILABLE;
}



static int graphics_ubo_merges_current(const VkExec *ex, const VkExecGraphicsScratch *grant) {
    if (!grant) return 1;
    for (uint32_t i = 0; i < grant->ubo_merge_count; ++i)
        if (!graphics_ubo_merge_current(ex, &grant->ubo_merges[i])) return 0;
    return 1;
}
static VkExecGraphicsResult graphics_scratch_failure(VkExecGraphicsDraw *draw, VkExecPreparationReason reason,
                                                       VkExecGraphicsResult result, int detail, uint32_t role) {
    vk_exec_graphics_failure_set(draw, &(VkExecPreparationFailure){.owner = VK_EXEC_PREPARATION_SCRATCH,
        .reason = reason, .result = result, .detail = detail, .role = role, .slot = UINT32_MAX});
    return result;
}
static VkExecGraphicsResult graphics_scratch_wait(VkExecGraphicsDraw *draw, int ordered, VkDrawScratchWaitContext *wait,
                                                  VkResult result, RcVmaDependency *dependency, uint64_t *observed_prior,
                                                  int *tried_visible_spare, uint32_t role) {
    if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) return VK_EXEC_GRAPHICS_STOPPED;
    if (result != VK_NOT_READY)
        return graphics_scratch_failure(draw, VK_EXEC_PREPARATION_PLACEMENT, VK_EXEC_GRAPHICS_UNAVAILABLE, result, role);
    if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    if (!dependency->selected)
        return graphics_scratch_failure(draw, VK_EXEC_PREPARATION_PRESSURE, VK_EXEC_GRAPHICS_UNAVAILABLE, result, role);
    RcBudgetReadiness now;
    resource_core_budget_readiness(1, &now);
    uint64_t older = vk_exec_draw_graphics_scratch_prior_useful(wait->ex, wait->bytes, dependency, &now);
    VkSyncProgressResult progress;
    if (older > *observed_prior && older < wait->ex->fence) {
        *observed_prior = older;
        progress = older <= vk_sync_fence_done() ? VK_SYNC_PROGRESS_COMPLETE : vk_sync_progress_wait_prior(older);
    } else {
        // A spare visible through an unsuccessful retry is no new evidence.
        int (*spare_ready)(void *) = *tried_visible_spare ? NULL : vk_exec_draw_graphics_scratch_spare_ready;
        progress = vk_sync_progress_wait_capacity(dependency, spare_ready, wait);
        if (progress == VK_SYNC_PROGRESS_COMPLETE && spare_ready && spare_ready(wait)) *tried_visible_spare = 1;
    }
    if (progress == VK_SYNC_PROGRESS_STOPPED || progress == VK_SYNC_PROGRESS_STOPPED_AFTER_CUT)
        return VK_EXEC_GRAPHICS_STOPPED;
    if (progress != VK_SYNC_PROGRESS_COMPLETE)
        return graphics_scratch_failure(draw, VK_EXEC_PREPARATION_PRESSURE, VK_EXEC_GRAPHICS_UNAVAILABLE, result, role);
    return VK_EXEC_GRAPHICS_READY;
}
static VkExecGraphicsResult graphics_scratch_ready(VkExec *ex, VkExecGraphicsDraw *draw, int ordered) {
    if (draw->scratch) {
        if (graphics_ubo_merges_current(ex, draw->scratch)) return VK_EXEC_GRAPHICS_READY;
        vk_exec_draw_graphics_scratch_finish(&draw->scratch);
    }
    VkDrawScratchWaitContext wait = {.ex = ex};
    uint64_t observed_prior = 0;
    int tried_visible_spare = 0;
    for (;;) {
        RcVmaDependency dependency = {0};
        VkResult result = vk_exec_draw_graphics_scratch_prepare(ex, &draw->state, draw->use.info, draw->opcode,
            draw->payload, ordered, &draw->scratch, &wait.bytes, &dependency);
        if (result == VK_ERROR_DEVICE_LOST) vk_device_lost_check(result, "preparing graphics binding scratch");
        if (result == VK_SUCCESS)
            return vk_sync_stopping() || vk_device_is_lost() ? VK_EXEC_GRAPHICS_STOPPED : VK_EXEC_GRAPHICS_READY;
        VkExecGraphicsResult ready = graphics_scratch_wait(draw, ordered, &wait, result, &dependency,
                                                            &observed_prior, &tried_visible_spare, UINT32_MAX);
        if (ready != VK_EXEC_GRAPHICS_READY) return ready;
    }
}

typedef enum { RC_REGISTRY_OK, RC_REGISTRY_STALE, RC_REGISTRY_UNSUPPORTED } RcRegistryResult;
static int native_attempts, legacy_attempts, native_supported=1;
static int vk_mem_span_capture_current(const VkMemSpanCapture *hold,const VkMemSpan *span) {
    return hold==&argument_capture && span->buffer==80 && argument_current;
}
static void vk_mem_span_capture_release(VkMemSpanCapture **hold) {
    assert(*hold==&argument_capture);
    *hold=NULL;
}
static RcRegistryResult vk_mem_span_native_input(uint64_t address,uint64_t size,int clamp,VkMemSpan *span,
                                                 VkMemSpanCapture **hold) {
    assert(address==0x4000&&(size==20||size==12)&&!clamp&&!*hold);
    native_attempts++;
    if (!native_supported) return RC_REGISTRY_UNSUPPORTED;
    *span=(VkMemSpan){.buffer=80,.offset=8};*hold=&argument_capture;
    return RC_REGISTRY_OK;
}
static int graphics_argument_span(uint64_t address,uint64_t size,uint32_t alignment,VkMemSpan *span,
                                  VkMemSpanCapture **hold) {
    assert(!native_supported&&address==0x4000&&size==20&&alignment==4&&!*hold);
    legacy_attempts++;
    *span=(VkMemSpan){.buffer=91,.offset=4};*hold=&argument_capture;return 1;
}

static VkExecGraphicsResult graphics_indirect_select(VkExecGraphicsDraw *draw, uint64_t address, uint64_t size) {
    if (draw->indirect_hold)
        return vk_mem_span_capture_current(draw->indirect_hold, &draw->indirect) ?
               VK_EXEC_GRAPHICS_READY : VK_EXEC_GRAPHICS_INVALIDATED;
    if (!address) return VK_EXEC_GRAPHICS_COMPAT;
    RcRegistryResult retained = vk_mem_span_native_input(address, size, 0, &draw->indirect, &draw->indirect_hold);
    if (retained == RC_REGISTRY_UNSUPPORTED)
        return graphics_argument_span(address, size, 4, &draw->indirect, &draw->indirect_hold) ?
               VK_EXEC_GRAPHICS_READY : VK_EXEC_GRAPHICS_COMPAT;
    if (retained != RC_REGISTRY_OK)
        return retained == RC_REGISTRY_STALE ? VK_EXEC_GRAPHICS_INVALIDATED : VK_EXEC_GRAPHICS_UNAVAILABLE;
    if (draw->indirect.offset % 4) {
        vk_mem_span_capture_release(&draw->indirect_hold);
        return VK_EXEC_GRAPHICS_COMPAT;
    }
    draw->exact_indirect = 1;
    return VK_EXEC_GRAPHICS_READY;
}
static int graphics_ubo_merge_has_native(const VkExecGraphicsScratch *grant) {
    if (!grant) return 0;
    for (uint32_t i = 0; i < grant->ubo_merge_count; ++i)
        if (grant->ubo_merges[i].native_count) return 1;
    return 0;
}
static int graphics_ubo_merge_record_for_draw(VkExec *ex, VkExecGraphicsDraw *draw) {
    if (!draw || !graphics_ubo_merge_has_native(draw->scratch)) return 1;
    if (!draw->pass || !vk_exec_graphics_pass_current(ex, draw->pass)) return 0;
    if (!ex->in_pass) return graphics_ubo_merge_record_native(ex, draw->scratch);
    if (!vk_exec_graphics_pass_reopen_allowed(draw->pass)) return 0;

    // Copy commands cannot be recorded inside rendering. Close with STORE, materialize the admitted
    // uniform pieces, then capture the same targets and feedback layout for a LOAD reopen.
    if (ex->in_pass) vk_exec_pass_end(ex);
    if (ex->in_pass || !graphics_ubo_merge_record_native(ex, draw->scratch)) return 0;
    VkExecGraphicsPass *resumed = NULL;
    if (vk_exec_graphics_pass_capture_seeded(ex, 1, draw->attachment_seeds, &resumed, NULL) != VK_EXEC_GRAPHICS_PASS_READY ||
        !resumed || !vk_exec_graphics_pass_current(ex, resumed) ||
        !vk_exec_graphics_pass_reopen_match(draw->pass, resumed)) {
        vk_exec_graphics_pass_cancel(&resumed);
        return 0;
    }
    vk_exec_graphics_pass_cancel(&draw->pass);
    draw->pass = resumed;
    return 1;
}
static int graphics_native_rmw_order_for_draw(VkExec *ex, VkExecGraphicsDraw *draw) {
    SelectedStorageWriters *writers = draw ? draw->selected_writers : NULL;
    if (!writers || !writers->rmw || draw->opcode == OP_DRAW_MESH_IND) return 1; // The indirect ring orders earlier writes.
    VkExecGraphicsPass *before = draw->pass;
    int temporary = ex->in_pass && !before;
    if (temporary &&
        vk_exec_graphics_pass_capture_seeded(ex, 1, draw->attachment_seeds, &before, NULL) != VK_EXEC_GRAPHICS_PASS_READY) {
        if (before) vk_exec_graphics_pass_cancel(&before);
        return 0;
    }
    const int reopened = ex->in_pass;
    int ready = !reopened || (before && vk_exec_graphics_pass_current(ex, before) && vk_exec_graphics_pass_reopen_allowed(before));
    if (ready && reopened) vk_exec_pass_end(ex);
    if (ready && !ex->in_pass && vk_mem_native_rmw_word_order(writers->rmw, ex->cb)) ex->recorded++;
    else ready = 0;
    if (ready && reopened) {
        VkExecGraphicsPass *after = NULL;
        ready = vk_exec_graphics_pass_capture_seeded(ex, 1, draw->attachment_seeds, &after, NULL) == VK_EXEC_GRAPHICS_PASS_READY &&
            after && vk_exec_graphics_pass_current(ex, after) && vk_exec_graphics_pass_reopen_match(before, after);
        if (ready && !temporary) {
            vk_exec_graphics_pass_cancel(&draw->pass);
            draw->pass = after;
        } else vk_exec_graphics_pass_cancel(&after);
    }
    if (temporary) vk_exec_graphics_pass_cancel(&before);
    return ready;
}
static int graphics_draw_activate(VkExec *ex, VkExecGraphicsDraw *draw, VkExecPoolRequirement *requirement) {
    if (draw->activated || !draw->use.revision) {
        vk_exec_required_graphics_unavailable(ex, draw->opcode, "graphics draw activation has no Ready receipt");
        return 0;
    }
    if (!graphics_native_rmw_order_for_draw(ex, draw)) {
        vk_exec_required_graphics_unavailable(ex, draw->opcode, "selected mesh word could not be ordered before rendering");
        return 0;
    }
    if (!graphics_ubo_merge_record_for_draw(ex, draw)) {
        vk_exec_required_graphics_unavailable(ex, draw->opcode, "ordered uniform native fragments could not be copied before rendering");
        return 0;
    }
    if (!graphics_vertices_record(ex, draw)) return 0;
    if (draw->exact_index) {
        if (!vk_mem_span_record_input(draw->index_hold, &draw->index)) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained index mapping changed");
            return 0;
        }
        vk_exec_record_native_input_provider(ex, &draw->index_hold);
    }
    if (draw->exact_indirect) {
        if (!vk_mem_span_record_input(draw->indirect_hold, &draw->indirect)) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained draw argument mapping changed");
            return 0;
        }
        vk_exec_record_native_input_provider(ex, &draw->indirect_hold);
    }
    draw->activated = 1;
    if (draw->opcode == OP_DRAW_MESH_IND) {
        if (!draw->exact_indirect) {
            const p_draw_mesh_ind *indirect = draw->payload;
            if (!graphics_argument_use(ex, draw->opcode, indirect->ind, sizeof(VkDrawMeshTasksIndirectCommandEXT),
                                        &draw->indirect, &draw->indirect_hold))
                return 0;
            VK_MEM_USE(draw->indirect);
        }
        if (!mesh_ring_entry(ex, draw->payload, &draw->indirect, &draw->mesh_ring_offset)) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "indirect mesh arguments could not be prepared");
            return 0;
        }
    }
    if (!vk_exec_graphics_pass_activate(ex, draw->pass)) {
        vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained graphics pass changed before activation");
        return 0;
    }
    if (draw->hud_incomplete) vk_dlaa_hud_incomplete();
    uint32_t feedback = draw->feedback.sampled & draw->feedback.layouts;
    if ((draw->feedback.sampled & ex->fbl_mask) != feedback) {
        vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained feedback layout changed before draw");
        return 0;
    }
    if (draw->feedback.dirty) vk_exec_frame.fb_draws++;
    return graphics_record_state(ex, &draw->state, draw->use.pipeline, draw->use.info, feedback,
                                 draw->mesh, 0, draw->direct_mesh, requirement, draw);
}

#if REAL_FIXED_INDIRECT
static void test_fixed_indirect_activation(void) {
    VkExec ex={.fence=7};
    VkExecGraphicsPass pass={0};
    const p_draw_mesh_ind payload={0x4000};
    argument_probe=argument_current=1;
    failed=0;
    for (int mesh=0;mesh<=1;mesh++) {
        writes=activations=input_records=mesh_records=0;
        VkExecGraphicsDraw draw={.opcode=mesh?OP_DRAW_MESH_IND:OP_DRAW_IDX_IND,.mesh=mesh,
            .payload=&payload,.pass=&pass,.scratch=&granted_scratch,
            .use={&fast_info,(VkPipeline)(uintptr_t)13,&pending_pipeline}};
        assert(graphics_indirect_select(&draw,payload.ind,mesh?12:20)==VK_EXEC_GRAPHICS_READY && draw.exact_indirect);
        needed_state=&draw.state;
        assert(graphics_draw_activate(&ex,&draw,NULL) && writes==1 && activations==1 &&
               input_records==1 && mesh_records==mesh && !draw.indirect_hold);
    }
    writes=activations=input_records=0;
    VkExecGraphicsDraw rejected={.payload=&payload,.pass=&pass,.use={&fast_info,(VkPipeline)(uintptr_t)13,&pending_pipeline}};
    assert(graphics_indirect_select(&rejected,payload.ind,20)==VK_EXEC_GRAPHICS_READY);
    argument_current=0;
    assert(graphics_indirect_select(&rejected,payload.ind,20)==VK_EXEC_GRAPHICS_INVALIDATED);
    assert(!graphics_draw_activate(&ex,&rejected,NULL) && failed==1 && !input_records && !writes && !activations);
    assert(native_attempts==3&&!legacy_attempts);
    vk_mem_span_capture_release(&rejected.indirect_hold);
    native_supported=0;
    VkExecGraphicsDraw cold={0};
    assert(graphics_indirect_select(&cold,payload.ind,20)==VK_EXEC_GRAPHICS_READY && !cold.exact_indirect);
    assert(native_attempts==4&&legacy_attempts==1&&cold.indirect.buffer==91);
    vk_mem_span_capture_release(&cold.indirect_hold);
    argument_probe=0;
}
#endif

#if REAL_UBO_PASS_SPLIT
static void test_ubo_pass_split(void) {
    VkExec ex = {.fence = 7, .in_pass = 1};
    VkTexImage original_loan = {.image = (VkImage)(uintptr_t)6}, resumed_loan = original_loan;
    VkExecGraphicsPass prior = {.fence = 7, .rt.target_registration = 17, .shape = {
        .in_pass = 1, .feedback_dirty = 1,
        .pass_w = 129, .pass_h = 128, .pass_layers = 1, .pass_scale = 1, .pass_samples = 1, .pass_ncolor = 1,
        .pass_color = {VK_FORMAT_R8G8B8A8_UNORM}, .pipe_color_fmt = {NVN_FORMAT_R8},
    }};
    prior.shape.color[0] = (VkExecTarget){.image = original_loan.image, .img = &original_loan,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .view_type = VK_IMAGE_VIEW_TYPE_2D,
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .nvn_format = NVN_FORMAT_R8,
        .width = 129, .height = 128, .scale = 1, .layers = 1, .samples = 1, .exact_snapshot = 1};
    GraphicsUboMerge merge = {.current = 1, .native_count = 1};
    granted_scratch = (VkExecGraphicsScratch){.ubo_merges = &merge, .ubo_merge_count = 1};
    VkExecGraphicsDraw draw = {.scratch = &granted_scratch, .pass = &prior, .attachment_seeds = {&attachment_seed}};
    unsigned ends = end_count;

    reopen_shape = prior.shape;
    reopen_rt = prior.rt;
    reopen_shape.in_pass = 0;
    reopen_shape.feedback_dirty = 0;
#if REAL_UBO_REOPEN_MATCH
    reopen_shape.color[0].img = &resumed_loan;
    assert(reopen_shape.color[0].img != prior.shape.color[0].img);
    VkExecGraphicsPass same = {.shape = reopen_shape, .rt = reopen_rt, .fence = ex.fence};
    assert(vk_exec_graphics_pass_reopen_match(&prior, &same));
    same.shape.color[0].base_layer++;
    assert(!vk_exec_graphics_pass_reopen_match(&prior, &same));
    same.shape.color[0].base_layer--;
    same.shape.color[0].exact_snapshot = 0;
    assert(!vk_exec_graphics_pass_reopen_match(&prior, &same));
    same.shape.color[0].exact_snapshot = 1;
    same.rt.target_registration++;
    assert(!vk_exec_graphics_pass_reopen_match(&prior, &same));
#else
    (void)resumed_loan;
#endif
    assert(graphics_ubo_merge_record_for_draw(&ex, &draw));
    assert(!ex.in_pass && draw.pass == &reopened && end_count == ends + 1 && split_captures == 1 && split_cancels == 1);
    assert(vk_exec_graphics_pass_shape(draw.pass)->color[0].img == reopen_shape.color[0].img);

    ex.in_pass = 1;
    draw.pass = &prior;
    reopen_shape.color[0].image = (VkImage)(uintptr_t)7;
    assert(!graphics_ubo_merge_record_for_draw(&ex, &draw));
    assert(!ex.in_pass && draw.pass == &prior && end_count == ends + 2 && split_captures == 2 && split_cancels == 2);

    ex.in_pass = 1;
    reopen_shape.color[0].image = prior.shape.color[0].image;
    prior.withheld = 1;
    assert(!graphics_ubo_merge_record_for_draw(&ex, &draw));
    assert(ex.in_pass && draw.pass == &prior && end_count == ends + 2 && split_captures == 2 && split_cancels == 2);

    prior.withheld = 0;
    reopen_withheld = 1;
    assert(!graphics_ubo_merge_record_for_draw(&ex, &draw));
    assert(!ex.in_pass && draw.pass == &prior && end_count == ends + 3 && split_captures == 3 && split_cancels == 3);

    ex.in_pass = 1;
    reopen_withheld = 0;
    prior.shape.hud_alpha_attachment = 1;
    assert(!graphics_ubo_merge_record_for_draw(&ex, &draw));
    assert(ex.in_pass && draw.pass == &prior && end_count == ends + 3 && split_captures == 3 && split_cancels == 3);
#if REAL_UBO_REOPEN_ALLOWED
    prior.shape.hud_alpha_attachment = 0;
    prior.hook_cb = (VkCommandBuffer)(uintptr_t)1;
    assert(!graphics_ubo_merge_record_for_draw(&ex, &draw));
    prior.hook_cb = VK_NULL_HANDLE;
    prior.barrier_cb = (VkCommandBuffer)(uintptr_t)1;
    assert(!graphics_ubo_merge_record_for_draw(&ex, &draw));
    assert(ex.in_pass && draw.pass == &prior && end_count == ends + 3 && split_captures == 3 && split_cancels == 3);
#endif

    ex.in_pass = 0;
    reopened.withheld = 0;
    draw.pass = &reopened;
    assert(graphics_ubo_merge_record_for_draw(&ex, &draw));
    assert(draw.pass == &reopened && end_count == ends + 3 && split_captures == 3 && split_cancels == 3);
#if REAL_UBO_REOPEN_MATCH
    puts("Graphics UBO reopen: distinct loans, exact target and current receipts passed");
#endif
    granted_scratch = (VkExecGraphicsScratch){0};
}
#endif

static void test_required_one_shot(void) {
    VkExec ex = {.fence = 7};
    VkExecGraphicsPass pass = {0};
    VkExecGraphicsDraw draw = {.program_serial = 11, .payload = &ex, .pass = &pass};
    needed_state = &draw.state;
    assert(graphics_pipeline_ready(&ex, &draw, 0) == VK_EXEC_GRAPHICS_NEEDS_ORDERED);
    assert(!writes && !builds && !activations && !grows);
    assert(graphics_pipeline_ready(&ex, &draw, 1) == VK_EXEC_GRAPHICS_READY);
    assert(builds == 1 && waits == 2 && !writes && !activations);
    assert(graphics_scratch_ready(&ex, &draw, 1) == VK_EXEC_GRAPHICS_READY);
    assert(prior_waits == 2 && grows == 3 && !writes && !activations);
#if REAL_UBO_MERGE
    assert(graphics_ubo_merges_current(&ex, NULL) && !merge_checks);
    GraphicsUboMerge merges[] = {{.current = 1}, {.current = 1}};
    granted_scratch.ubo_merges = merges;
    granted_scratch.ubo_merge_count = 2;
    assert(graphics_scratch_ready(&ex, &draw, 1) == VK_EXEC_GRAPHICS_READY);
    assert(merge_checks == 2 && !scratch_finishes && grows == 3);
    merges[1].current = 0;
    assert(graphics_scratch_ready(&ex, &draw, 1) == VK_EXEC_GRAPHICS_READY);
    assert(merge_checks == 4 && scratch_finishes == 1 && grows == 4 && prior_waits == 2);
    assert(draw.scratch == &granted_scratch && !writes && !activations);
#endif
    assert(graphics_draw_activate(&ex, &draw, NULL) && activations == 1 && writes == 1);
    assert(!graphics_draw_activate(&ex, &draw, NULL) && failed == 1 && writes == 1);

    VkExecGraphicsDraw denied = {.payload = &ex, .pass = &pass};
    needed_state = &denied.state;
    writes = activations = 0;
    hard_requested = 1;
    assert(graphics_pipeline_ready(&ex, &denied, 1) == VK_EXEC_GRAPHICS_UNAVAILABLE);
    assert(!graphics_draw_activate(&ex, &denied, NULL) && failed == 2 && !writes && !activations);
    hard_requested = 0;
    stop_requested = 1;
    assert(graphics_pipeline_ready(&ex, &denied, 1) == VK_EXEC_GRAPHICS_STOPPED);
    assert(!writes && !activations);
}


typedef enum { VK_TEXTURE_SAMPLE_READY, VK_TEXTURE_SAMPLE_FALLBACK, VK_TEXTURE_SAMPLE_ABSENT,
               VK_TEXTURE_SAMPLE_GONE, VK_TEXTURE_SAMPLE_UNAVAILABLE } VkTextureSampleStatus;
enum { VK_TEXTURE_READ_FORCE_COMPAT = 2 };
typedef struct {
    const VkTexImage *image;
    uint64_t registration;
    int native_slot, historical, canonical, projected;
} VkTextureSample;
typedef struct { uint64_t registration; int native_slot, canonical, unbacked, projected; } VkTextureReadKey;
typedef struct { int exact; } GfxShaderRes;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct VkTextureAliasRead VkTextureAliasRead;
typedef struct {
    const GfxShaderRes *resource;
    uint64_t handle, token;
    VkTextureSample sample;
    VkTexImage image;
    VkTextureAliasRead *alias;
} GraphicsSample;
static __attribute__((unused)) int vk_texture_alias_sample_current_locked(int logical, VkTextureAliasRead *alias) {
    (void)logical; (void)alias; assert(0); return 0;
}
typedef struct { uint64_t serial; } TestDescriptor;
typedef struct { TestDescriptor t; } Tex;
typedef struct {
    struct { uint64_t id; } handle;
    uint64_t publication;
    TestDescriptor descriptor;
} TextureRegistration;
typedef struct { int used,finalized; uint64_t pool_owner; TextureRegistration *registration; Tex *entry; } TexSlot;
enum { VK_TEXTURE_REGISTRATION_CURRENT, VK_TEXTURE_REGISTRATION_EXACT,
       VK_TEXTURE_REGISTRATION_ABSENT = -1, VK_TEXTURE_REGISTRATION_GONE = -2 };
#define NVN_HANDLE_TEX(h) ((int)((h) & 0xfffff))
static const VkTexImage warm_sample = {(VkImage)(uintptr_t)91, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
static TexSlot tslots[1256];
static const int ntslots = sizeof tslots / sizeof *tslots;
static struct { int calls; } binding_path;
enum { VK_TEXTURE_BINDING_SOURCE = 2 };
static int compatibility_current, canonical_current = 1, projected_current;
static int registration_status, native_selection = 258, warm_is_canonical = 1, alias_status;
static unsigned registration_calls, native_queries, alias_queries, legacy_tokens;
typedef struct { int status; } VkTextureAliasFailure;
static VkTextureAliasRead *const acquired_alias = (VkTextureAliasRead *)(uintptr_t)17;
static TextureRegistration warm_registration = {.handle.id=741,.publication=4,.descriptor.serial=80};
static Tex warm_owner = {.t.serial=80};
static int texture_registration_resolve(int logical, const TextureRegistration **record, int *native) {
    assert(logical == 731 && record && native);
    *record = &warm_registration;
    *native = native_selection;
    registration_calls++;
    return registration_status;
}
static int vk_texture_alias_sample_capture_locked(int logical, VkTextureAliasRead **out, VkTextureSample *sample,
                                                   VkTexImage *shape, int force, VkTextureAliasFailure *failure) {
    assert(logical == 731 && !force && !*out && sample && shape);
    alias_queries++;
    if (alias_status > 0) { *out = acquired_alias; *shape = warm_sample; }
    if (alias_status < 0 && failure) failure->status = 17;
    return alias_status;
}
static uint64_t vk_exec_texture_pool(void) { return 7; }
static uint64_t vk_texture_registration_publication(void) { return 5; }
static Tex *texture_binding_entry(const TexSlot *slot, int native) {
    assert(native == 1255);
    return slot->entry;
}
static Tex *texture_read_key_image(const TexSlot *slot, VkImage image) {
    assert(image == warm_sample.image);
    return slot->entry;
}
static int source_binding_receipt(Tex *owner, RcRegistryPosition *write) {
    assert(owner && !write);
    return canonical_current;
}
static VkTextureSampleStatus vk_texture_sample_query_locked(int native, VkTextureSample *sample) {
    assert(native == 258);
    native_queries++;
    *sample = (VkTextureSample){.image = &warm_sample, .registration = warm_registration.handle.id,
                               .canonical = warm_is_canonical};
    return VK_TEXTURE_SAMPLE_READY;
}
static Tex *texture_projected_sample_locked(const TexSlot *slot,int native,VkImage expected,
                                            VkTextureSample *sample,RcRegistryPosition *next) {
    assert(native==1255 && slot==&tslots[native] && expected==warm_sample.image && !sample && !next);
    return projected_current ? slot->entry : NULL;
}
static uint64_t token_of(uint64_t handle) { legacy_tokens++; return handle + 1; }
static int vk_texture_binding_receipt_locked(int native, VkImage image, RcRegistryPosition *write) {
    assert(!write);
    return image == warm_sample.image && (native == 258 || (native == 1255 && compatibility_current));
}
static int vk_texture_sample_unbacked_current_locked(VkTextureReadKey key) {
    (void)key; assert(0); return 0;
}
static int vk_texture_registration_expected_locked(int logical, VkImage *image) {
    (void)logical; (void)image;
    return 0;
}


VkTextureSampleStatus vk_texture_select_sample_locked(int logical, unsigned flags, VkTextureSample *out) {
    const TextureRegistration *history;
    int native;
    int historical = texture_registration_resolve(logical, &history, &native);
    VkTextureSampleStatus status = VK_TEXTURE_SAMPLE_FALLBACK;
    *out = (VkTextureSample){.native_slot = native, .historical = historical};
    if (historical == VK_TEXTURE_REGISTRATION_GONE) return VK_TEXTURE_SAMPLE_GONE;
    if (historical == VK_TEXTURE_REGISTRATION_ABSENT || (!historical && native < 0)) return VK_TEXTURE_SAMPLE_ABSENT;
    if (!historical && !(flags & VK_TEXTURE_READ_FORCE_COMPAT)) {
        status = vk_texture_sample_query_locked(native, out);
        if (status == VK_TEXTURE_SAMPLE_FALLBACK &&
            texture_projected_sample_locked(&tslots[native], native, VK_NULL_HANDLE, out, NULL))
            status = VK_TEXTURE_SAMPLE_READY;
        out->native_slot = native;
    }
    return status;
}
static const TexSlot *texture_read_key_slot(VkTextureReadKey key) {
    if (!key.registration || key.native_slot < 0 || key.native_slot >= ntslots) return NULL;
    const TexSlot *slot = &tslots[key.native_slot];
    return slot->used && !slot->finalized && slot->pool_owner == vk_exec_texture_pool() && slot->registration &&
        slot->registration->handle.id == key.registration &&
        slot->registration->publication <= vk_texture_registration_publication() ? slot : NULL;
}
static int texture_read_key_compatibility(const TexSlot *slot, int native_slot) {
    const Tex *e = texture_binding_entry(slot, native_slot);
    return e && e->t.serial == slot->registration->descriptor.serial;
}
int vk_texture_resolved_receipt_locked(VkTextureReadKey key, VkImage expected, RcRegistryPosition *next_write) {
    const TexSlot *slot = texture_read_key_slot(key);
    if (!slot) return 0;
    if (key.projected)
        return expected && texture_projected_sample_locked(slot, key.native_slot, expected, NULL, next_write) ?
            VK_TEXTURE_BINDING_SOURCE : 0;
    if (!key.canonical)
        return texture_read_key_compatibility(slot, key.native_slot) ?
            vk_texture_binding_receipt_locked(key.native_slot, expected, next_write) : 0;
    Tex *e = texture_read_key_image(slot, expected);
    if (!e) return 0;
    binding_path.calls++;
    if (next_write) *next_write = (RcRegistryPosition){0};
    return source_binding_receipt(e, next_write);
}
static VkTextureSampleStatus graphics_select_sample_locked(int logical, unsigned flags, VkTextureSample *sample,
    VkTextureAliasRead **alias, VkTexImage *alias_shape, VkTextureAliasFailure *failure) {
    VkTextureSampleStatus status = vk_texture_select_sample_locked(logical, flags, sample);
    // These exact materials already carry ordered source proof.
    if (status == VK_TEXTURE_SAMPLE_ABSENT || sample->historical ||
        (status == VK_TEXTURE_SAMPLE_READY && (sample->canonical || sample->projected))) return status;
    int composed = vk_texture_alias_sample_capture_locked(logical, alias, sample, alias_shape, 0, failure);
    if (composed < 0) return VK_TEXTURE_SAMPLE_UNAVAILABLE;
    return composed > 0 ? VK_TEXTURE_SAMPLE_READY : status;
}
static int graphics_sample_shape_current(const GraphicsSample *sample) {
    if (sample->sample.historical == VK_TEXTURE_REGISTRATION_ABSENT)
        return vk_texture_registration_expected_locked(NVN_HANDLE_TEX(sample->handle), NULL) ==
            VK_TEXTURE_REGISTRATION_ABSENT;
    if (!sample->image.image && sample->sample.registration && !sample->alias)
        return vk_texture_sample_unbacked_current_locked((VkTextureReadKey){.registration = sample->sample.registration,
            .native_slot = sample->sample.native_slot, .unbacked = 1});
    if (sample->alias)
        return vk_texture_alias_sample_current_locked(NVN_HANDLE_TEX(sample->handle), sample->alias);
    if (sample->sample.registration) {
        VkTextureReadKey key = {.registration = sample->sample.registration, .native_slot = sample->sample.native_slot,
                                .canonical = sample->sample.canonical, .projected = sample->sample.projected};
        return vk_texture_resolved_receipt_locked(key, sample->image.image, NULL);
    }
    if (!sample->sample.historical)
        return sample->token && token_of(sample->handle) == sample->token &&
            vk_texture_binding_receipt_locked(sample->sample.native_slot, sample->image.image, NULL);
    VkImage exact = VK_NULL_HANDLE;
    return vk_texture_registration_expected_locked(NVN_HANDLE_TEX(sample->handle), &exact) ==
        VK_TEXTURE_REGISTRATION_EXACT && exact == sample->image.image;
}
static VkExecGraphicsResult graphics_sample_admit(const GraphicsSample *sample, int ordered) {
    if (graphics_sample_shape_current(sample)) return VK_EXEC_GRAPHICS_READY;
    if (!ordered) return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    if (sample->sample.canonical || sample->sample.projected || sample->sample.historical)
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    return VK_EXEC_GRAPHICS_COMPAT;
}
static void test_warm_sample_selection(void) {
    tslots[258] = (TexSlot){.used=1,.pool_owner=7,.registration=&warm_registration,.entry=&warm_owner};
    VkTextureSample sample = {0};
    VkTextureAliasRead *alias = NULL;
    VkTexImage shape;
    alias_status = -1; // The raw alias probe would fail this qualified current source.
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape, NULL) == VK_TEXTURE_SAMPLE_READY);


    assert(sample.image == &warm_sample && sample.canonical && sample.native_slot == 258 &&
           sample.registration == warm_registration.handle.id && !alias);
    assert(registration_calls == 1 && native_queries == 1 && !alias_queries);
    uint64_t handle = 731;
    uint64_t token = sample.registration || sample.historical ? 0 : token_of(handle);
    GraphicsSample selected = {.handle = handle, .token = token, .sample = sample, .image = *sample.image};
    assert(!legacy_tokens && graphics_sample_shape_current(&selected));
    TextureRegistration replacement = warm_registration;
    replacement.handle.id++;
    tslots[258].registration = &replacement;
    assert(!graphics_sample_shape_current(&selected)); // Same image handle cannot validate the wrong publication.
    tslots[258].registration = &warm_registration;
    canonical_current = 0;
    assert(!graphics_sample_shape_current(&selected));
    canonical_current = 1;

    registration_status = VK_TEXTURE_REGISTRATION_ABSENT;
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape, NULL) == VK_TEXTURE_SAMPLE_ABSENT);
    registration_status = VK_TEXTURE_REGISTRATION_GONE;
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape, NULL) == VK_TEXTURE_SAMPLE_GONE);
    registration_status = VK_TEXTURE_REGISTRATION_EXACT;
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape, NULL) == VK_TEXTURE_SAMPLE_FALLBACK);
    assert(sample.historical == VK_TEXTURE_REGISTRATION_EXACT && !alias && native_queries == 1 && !alias_queries);

    registration_status = VK_TEXTURE_REGISTRATION_CURRENT;
    alias_status = 1; // A forced native/specialty request still asks its actual compatible provider.
    assert(graphics_select_sample_locked(731, VK_TEXTURE_READ_FORCE_COMPAT, &sample, &alias, &shape, NULL) ==
           VK_TEXTURE_SAMPLE_READY && alias == acquired_alias && native_queries == 1 && alias_queries == 1);
    alias = NULL;
    warm_is_canonical = 0; // A mutable alias receives its separate explicit source path.
    alias_status = -1;
    VkTextureAliasFailure failure = {0};
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape, &failure) == VK_TEXTURE_SAMPLE_UNAVAILABLE);
    assert(failure.status == 17);
    alias_status = 0;
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape, NULL) == VK_TEXTURE_SAMPLE_READY && !alias);
    assert(native_queries == 3 && alias_queries == 3);
}


static VkExecGraphicsResult choose_sample_admission(const GfxShaderRes *resource, uint64_t handle,
                                                      VkTextureSample sample, int ordered) {
    GraphicsSample selected = {.resource = resource, .handle = handle, .token = token_of(handle),
                               .sample = sample, .image = *sample.image};
    return graphics_sample_admit(&selected, ordered);
}


static void test_noncanonical_sample_admission(void) {
    TextureRegistration registration = {.handle.id = 6540, .publication = 5, .descriptor.serial = 80};
    Tex backing = {.t.serial = 40};
    tslots[1255] = (TexSlot){.used = 1, .pool_owner = 7, .registration = &registration, .entry = &backing};
    const GfxShaderRes *resource = &(GfxShaderRes){.exact = 1};
    uint64_t handle = 1255;
    VkTextureSample sample = {.image = &warm_sample, .registration = 6540, .native_slot = 1255};

    compatibility_current = 1;
    assert(choose_sample_admission(resource, handle, sample, 1) == VK_EXEC_GRAPHICS_COMPAT);
    assert(choose_sample_admission(resource, handle, sample, 0) == VK_EXEC_GRAPHICS_NEEDS_ORDERED);
    backing.t.serial = 80;
    assert(choose_sample_admission(resource, handle, sample, 0) == VK_EXEC_GRAPHICS_READY);
    assert(choose_sample_admission(resource, handle, sample, 1) == VK_EXEC_GRAPHICS_READY);
    compatibility_current = 0;
    assert(choose_sample_admission(resource, handle, sample, 1) == VK_EXEC_GRAPHICS_COMPAT);
    sample.canonical = 1;
    assert(choose_sample_admission(resource, handle, sample, 1) == VK_EXEC_GRAPHICS_READY);
    canonical_current = 0;
    assert(choose_sample_admission(resource, handle, sample, 0) == VK_EXEC_GRAPHICS_NEEDS_ORDERED);
    assert(choose_sample_admission(resource, handle, sample, 1) == VK_EXEC_GRAPHICS_UNAVAILABLE);
    canonical_current = 1;
    sample.canonical = 0;
    sample.projected = 1;
    compatibility_current = 1;
    assert(choose_sample_admission(resource, handle, sample, 1) == VK_EXEC_GRAPHICS_UNAVAILABLE);
    projected_current = 1;
    assert(choose_sample_admission(resource, handle, sample, 1) == VK_EXEC_GRAPHICS_READY);
    projected_current = 0;
}


static VkExecTarget target(const VkTexImage *image, unsigned mip, unsigned layer) {
    return (VkExecTarget){
        .image = image->image, .img = image, .level = mip, .base_layer = layer, .layers = 1,
        .width = 80, .height = 40, .samples = 1,
    };
}

static void test_feedback(void) {
    VkTexImage color = {(VkImage)(uintptr_t)1, VK_IMAGE_ASPECT_COLOR_BIT, 1, 0};
    VkTexImage depth = {(VkImage)(uintptr_t)2, VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1};
    VkTexImage no_usage = {(VkImage)(uintptr_t)3, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkExec ex = {.pass_ncolor = 3, .pass_layers = 1, .in_pass = 1, .fbl_mask = 0x100};
    ex.color[0] = target(&color, 2, 3);
    ex.color[1] = target(&color, 1, 3);
    ex.color[2] = target(&no_usage, 0, 0);
    ex.depth = target(&depth, 0, 0);
    selected[0] = (SubRange){color.image, 2, 3, 3, 4};
    selected[1] = (SubRange){depth.image, 0, 1, 0, 1};
    selected[2] = (SubRange){no_usage.image, 0, 1, 0, 1};
    nselected = 3;
    assert(attached_as(&ex, &selected[0]) == 1);
    SubRange wrong_layer = {color.image, 2, 3, 2, 3};
    SubRange wrong_image = {(VkImage)(uintptr_t)4, 2, 3, 3, 4};
    assert(attached_as(&ex, &wrong_layer) == 0);
    assert(attached_as(&ex, &wrong_image) == 0);

    C.feedback = VK_FEEDBACK_LAYOUT;
    ex.fb_dirty = 0x107;
    GraphicsFeedback plan = feedback_plan(&ex, feedback_scan(&ex, &primary), 0, 0, C.feedback);
    assert(plan.sampled == 0x105 && plan.learn == 0x101 && plan.layouts == 0x103 && plan.restart);
    assert(ex.fb_dirty == 0x107 && ex.fbl_mask == 0x100 && !color.fb_learned && !begin_count && !end_count);
    feedback_apply(&ex, &plan, 1);
    assert((plan.sampled & ex.fbl_mask) == 0x101);
    /* Layout belongs to both views of the image, feedback to the actual overlap only. */
    assert(begin_count == 1 && end_count == 1 && ex.fbl_mask == 0x103);
    assert(color.fb_learned && !no_usage.fb_learned && ex.fb_dirty == 0);

    ex.fb_dirty = 1;
    GraphicsFeedback reopen = feedback_plan(&ex, plan.sampled, 1, 0, C.feedback);
    assert(reopen.layouts == 0x103 && !reopen.restart && !reopen.learn && !reopen.dirty);
    assert(feedback_prepare(&ex, &primary) == 0x101 && begin_count == 1);
    ex.fb_dirty = 1;
    tonemap_shape = 1;
    ex.fbl_mask = 0;
    assert(feedback_prepare(&ex, &primary) == 0 && begin_count == 2 && ex.fbl_mask == 0);

    tonemap_shape = 0;
    C.feedback = VK_FEEDBACK_RESTART;
    ex.fb_dirty = 1;
    assert(feedback_prepare(&ex, &primary) == 0 && begin_count == 3 && end_count == 3);
    C.feedback = VK_FEEDBACK_OFF;
    ex.fb_dirty = 1;
    assert(feedback_prepare(&ex, &primary) == 0 && begin_count == 3);
}

static void test_hud_shape(void) {
    VkTexImage color = {(VkImage)(uintptr_t)5, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkExec ex = {.pass_ncolor = 1, .pass_layers = 1};
    ex.color[0] = target(&color, 0, 0);
    VkRenderingAttachmentInfo extra = {0};
    assert(!vk_dlaa_hud_attachment(&ex, &extra));

    D.hud_target = color.image;
    D.hl_at = D.presents = 7;
    D.alpha.w = 80;
    D.alpha.h = 40;
    D.alpha.view = (VkImageView)(uintptr_t)6;
#if REAL_HUD_SOURCE
    hud_use=(VkDlaaHudSource){.target=D.hud_target,.turn=D.hl_at,.coverage={D.alpha.w,D.alpha.h,D.alpha.view}};
    hud_sources.open=&hud_use;
#endif
    assert(vk_dlaa_hud_attachment(&ex, &extra) && extra.imageView == D.alpha.view);
    assert(incomplete == 0);

    VkPipeState state = {.fs = &primary, .color_fmt = {77}, .chmask.mask = 0xf};
    variant_available = 0;
    assert(!vk_hud_alpha_pipeline(&state));
    assert(state.color_fmt[0] == 77 && state.color_fmt[1] == NVN_FORMAT_R8);
    assert(state.fs == &primary && !(state.chmask.mask & 0xf0));
    variant_available = 1;
    assert(vk_hud_alpha_pipeline(&state));
    assert(state.fs == &coverage && (state.chmask.mask & 0xf0) == 0x10 && (state.color.blend_en & 2));

    ex.color[0].samples = 4;
    assert(!vk_dlaa_hud_attachment(&ex, &extra) && incomplete == 1);
    ex.color[0].samples = 1;
    D.presents++;
    assert(!vk_dlaa_hud_attachment(&ex, &extra) && incomplete == 1);
}

#if REAL_MESH_RMW
static void test_rmw_pass_order(void) {
    VkExec ex = {.fence = 7, .in_pass = 1, .cb = (VkCommandBuffer)(uintptr_t)4};
    VkExecGraphicsPass prior = {.fence = 7, .rt.target_registration = 17, .shape = {
        .in_pass = 1, .pass_w = 128, .pass_h = 128, .pass_layers = 1, .pass_scale = 1, .pass_samples = 1,
    }};
    SelectedStorageWriters writers = {.rmw = &selected_word};
    VkExecGraphicsDraw draw = {.pass = &prior, .selected_writers = &writers, .attachment_seeds = {&attachment_seed}};
    reopen_shape = prior.shape;
    reopen_shape.in_pass = 0;
    reopen_rt = prior.rt;
    reopen_withheld = 0;
    const unsigned ends = end_count;
    assert(graphics_native_rmw_order_for_draw(&ex, &draw));
    assert(!ex.in_pass && draw.pass == &reopened && rmw_barriers == 1 && ex.recorded == 1 && end_count == ends + 1);

    ex.in_pass = 1;
    draw.pass = &prior;
    prior.shape.hud_alpha_attachment = 1;
    assert(!graphics_native_rmw_order_for_draw(&ex, &draw));
    assert(ex.in_pass && draw.pass == &prior && rmw_barriers == 1 && end_count == ends + 1);

    prior.shape.hud_alpha_attachment = 0;
    draw.opcode = OP_DRAW_MESH_IND;
    assert(graphics_native_rmw_order_for_draw(&ex, &draw));
    assert(ex.in_pass && draw.pass == &prior && rmw_barriers == 1 && end_count == ends + 1);
}
#endif

int main(void) {
    test_feedback();
    test_hud_shape();
#if REAL_UBO_PASS_SPLIT
    test_ubo_pass_split();
#endif
#if REAL_MESH_RMW
    test_rmw_pass_order();
#endif
    test_required_one_shot();
#if REAL_FIXED_INDIRECT
    test_fixed_indirect_activation();
#endif
    test_warm_sample_selection();
    test_noncanonical_sample_admission();
    return 0;
}
