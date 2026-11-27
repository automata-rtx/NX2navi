"""Exercise the required draw's real sampled-member continuation and exact sibling checks."""
import os
import runpy
from pathlib import Path
import subprocess
import tempfile

function = runpy.run_path(str(Path(__file__).with_name("ordered_graphics_feedback_check.py")))["function"]


ROOT = Path(__file__).resolve().parents[1]
DRAW = Path(os.environ.get("GRAPHICS_RESTORE_SOURCE", ROOT / "runtime/vk_exec_draw.c")).read_text()

PREFIX = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { NVN_STAGE_VS = 0, NVN_STAGE_FS = 1, NVN_STAGE_TASK = 6, NVN_STAGE_MESH = 7,
       VK_FEEDBACK_OFF = 0, GFX_RES_TEX, VK_IMAGE_TYPE_2D = 0,
       VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_3D, VK_TEXTURE_REGISTRATION_CURRENT = 0,
       VK_TEXTURE_REGISTRATION_EXACT = 1, VK_TEXTURE_REGISTRATION_ABSENT = -1 };
#define NVN_HANDLE_TEX(h) ((int)(h))
#define VK_NULL_HANDLE 0
#define VK_SUCCESS 0
#define VK_ERROR_OUT_OF_HOST_MEMORY -1
#define VK_ERROR_OUT_OF_DEVICE_MEMORY -2
typedef uint64_t VkImage;
typedef int VkResult;
typedef struct { VkImage image; int skip, type; uint32_t width, height, format; } VkTexImage;
typedef struct { uint32_t width; } VkExtent2D;
typedef struct { int id; } GfxShader;
typedef struct { int pool, slot, count, exact, type; } GfxShaderRes;
typedef struct { GfxShader *vs,*ts,*fs; uint8_t feedback; } VkPipeState;
typedef struct { VkImage image; } VkExecTarget;
typedef struct {
    VkExecTarget color[8], depth;
    uint32_t pass_ncolor, feedback_dirty, fbl_mask;
    int in_pass;
    VkExtent2D tonemap_extent;
} VkExecGraphicsPassShape;
typedef struct { uint32_t sampled, layouts; int restart; } GraphicsFeedback;
typedef struct { uint64_t tex[8][3]; } VkExec;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t address, mapping; struct { uint64_t backing,offset,size; } range; } RcInterval;
typedef int VkTextureAliasPhase;
typedef struct { unsigned gate; } RcRegistryNativeImageFailure;
typedef struct { VkTextureAliasPhase phase; int status; RcInterval receiver; uint64_t registration,material_serial;
    VkImage image; RcRegistryNativeImageFailure coverage; } VkTextureAliasFailure;
enum { VK_TEXTURE_ALIAS_ORDER, VK_TEXTURE_ALIAS_MAPPING, VK_TEXTURE_ALIAS_LAYOUT, VK_TEXTURE_ALIAS_COVERAGE };
enum { RC_REGISTRY_OK, RC_REGISTRY_STALE, RC_REGISTRY_UNSUPPORTED, RC_REGISTRY_CAPACITY, RC_REGISTRY_BLOCKED };
typedef struct { unsigned id; } VkExecGpaSampleScope;
typedef struct { int live; } VkExecGraphicsPass, VkExecGraphicsScratch, VkGraphicsPipelineWait;
typedef uintptr_t VkImageView;
typedef struct { int live; } VkTextureAliasRead;
enum { VK_EXEC_ALIAS_READ_LIMIT = 8 };
#if REAL_DRAW_POOL
typedef struct { int held, current; } VkExecPoolGrant;
#endif
typedef struct { int revision; } VkGraphicsPipelineUse;
typedef struct { int input; } VkMemSpan, VkMemSpanCapture;
typedef struct { unsigned image; } VkTexturePresentSource;
typedef struct { unsigned logical; } VkTextureRestore;
typedef struct { uint64_t registration; int native_slot, canonical, unbacked, projected; } VkTextureReadKey;
typedef struct {
    const VkTexImage *image;
    int view, has_view, native_slot, historical, canonical, projected;
    uint64_t registration;
} VkTextureSample;
typedef struct { VkImage image; uint32_t level0, levels, layer0, layers; } ViewKey;
typedef struct { VkImage image; uint32_t l0, l1, a0, a1; } SubRange;
typedef enum { VK_TEXTURE_SAMPLE_READY, VK_TEXTURE_SAMPLE_PREPARE, VK_TEXTURE_SAMPLE_FALLBACK,
    VK_TEXTURE_SAMPLE_DEFERRED, VK_TEXTURE_SAMPLE_UNAVAILABLE, VK_TEXTURE_SAMPLE_ABSENT, VK_TEXTURE_SAMPLE_GONE,
    VK_TEXTURE_SAMPLE_CANONICAL_REFUSED, VK_TEXTURE_SAMPLE_UNBACKED } VkTextureSampleStatus;
typedef enum { VK_EXEC_GRAPHICS_READY, VK_EXEC_GRAPHICS_COMPAT, VK_EXEC_GRAPHICS_NEEDS_ORDERED,
    VK_EXEC_GRAPHICS_UNAVAILABLE, VK_EXEC_GRAPHICS_STOPPED, VK_EXEC_GRAPHICS_INVALIDATED } VkExecGraphicsResult;
enum { VK_EXEC_PREPARATION_NONE, VK_EXEC_PREPARATION_IMAGE, VK_EXEC_PREPARATION_ORDER, VK_EXEC_PREPARATION_MAPPING,
    VK_EXEC_PREPARATION_ATTACHMENT, VK_EXEC_PREPARATION_PLACEMENT, VK_EXEC_PREPARATION_PRESSURE };
typedef int VkExecPreparationReason;
typedef struct { int owner,reason; VkExecGraphicsResult result; int detail; uint32_t role,slot; RcInterval range;
    uint64_t registration,material_serial; VkImage image; RcRegistryNativeImageFailure coverage; const char *stage; }
    VkExecPreparationFailure;
typedef enum { VK_EXEC_RESTORE_READY, VK_EXEC_RESTORE_STOPPED, VK_EXEC_RESTORE_STALE,
    VK_EXEC_RESTORE_FAILED } VkExecRestoreResult;
enum { OP_DRAW_MESH_IND = 8, VK_TEXTURE_READ_REQUIRED = 1, VK_TEXTURE_READ_FORCE_COMPAT = 2 };
typedef struct {
    const GfxShader *shader;
    const GfxShaderRes *resource;
    uint64_t handle, token;
    VkTextureSample sample;
    VkTexImage image;
    VkTexturePresentSource *hold;
    VkTextureAliasRead *alias;
    int stage, member, seen;
} GraphicsSample;
typedef struct {
    struct { VkExecGraphicsScratch *scratch; unsigned descriptors; } task, mesh;
    VkExecGraphicsScratch *scratch_owner;
    struct { int native; } task_buffer;
} MfbDraw;
static void mfb_task_pointer_release(MfbDraw *mfb) { assert(mfb && !mfb->task_buffer.native); }
typedef struct { VkMemSpanCapture *native; void *mapped; VkMemSpan span; } EffectStorageCapture;
typedef struct { int prepared; EffectStorageCapture output; } DeviceStoragePointer;
typedef struct {
    GraphicsSample *samples;
    uint32_t sample_count;
    uint64_t scene;
    const void *payload;
    RcRegistryPosition read_position;
    VkTextureRestore *sample_restore;
    const GfxShader *restore_shader;
#if REAL_REPLAN
    const GfxShaderRes *restore_resource;
#else
    int restore_resource;
    uint32_t selected_overlap;
#endif
    uint64_t restore_handle;
    int restore_stage, restore_member, mesh;
    int activated, compatibility, feedback_selected, hud_incomplete;
    VkExecGraphicsPass *pass;
    MfbDraw *fallback;
    void *storage, *selected_writers;
    DeviceStoragePointer *pointer_sources;
    int pointer_outputs_ready;
    unsigned descriptors;
    uint32_t pointer_count;
#if REAL_DRAW_POOL
    VkExecPoolGrant *pool_grant;
#endif
    VkExecGraphicsScratch *scratch;
    VkGraphicsPipelineWait *wait;
    VkGraphicsPipelineUse use;
    VkMemSpan index, indirect;
    VkMemSpanCapture *index_hold, *indirect_hold;
#if REAL_VERTEX_INPUT
    int exact_index, vertices;
#endif
    VkPipeState state;
    GraphicsFeedback feedback;
    VkExecPreparationFailure failure;
    uint32_t opcode;
} VkExecGraphicsDraw;

static const GfxShaderRes resources[] = {{.slot=0,.count=3}};
static VkTexImage images[] = {{.image=101}, {.image=202}, {.image=303}};
static VkTexturePresentSource holds[3];
static VkTextureRestore retained;
static int locked, sibling_current, change_sibling, remove_restore_slot;
static int override_selection, refuse_alias, refuse_native_hold;
static VkTextureSampleStatus selection_status, resolve_status;
static const RcInterval selected_range={.address=24,.mapping=7,.range={.backing=5,.offset=32,.size=64}};
static unsigned queries[3], keeps[3], drops[3], captured, prepared, installed, canceled, sibling_checks;
static RcRegistryPosition position = {19, 22};
#if REAL_REPLAN
static int scratch_finished, pipeline_released, pass_finished, canonical_refresh;
#if REAL_DRAW_POOL
static int pool_released;
static int vk_exec_pool_grant_current(const VkExec *ex,const VkExecPoolGrant *grant) {
    assert(ex); return grant && grant->held && grant->current;
}
static void vk_exec_pool_grant_release(VkExecPoolGrant **out) {
    if (*out) { assert((*out)->held); (*out)->held=0; *out=NULL; pool_released++; }
}
#endif
static RcRegistryPosition vk_exec_resource_position(void) { return position; }
static int rc_registry_position_valid(RcRegistryPosition now) { return now.scene && now.ordinal; }
static int rc_registry_position_compare(RcRegistryPosition a, RcRegistryPosition b) {
    return a.scene != b.scene || a.ordinal != b.ordinal;
}
static int graphics_inputs_match(const VkExec *ex, uint32_t opcode, const void *payload, const VkExecGraphicsDraw *draw) {
    return ex && draw && opcode == draw->opcode && payload == draw->payload;
}
static int vk_mem_span_capture_current(const VkMemSpanCapture *hold, const VkMemSpan *span) {
    return hold->input == span->input;
}
#if REAL_VERTEX_INPUT
static void vk_mem_span_capture_release(VkMemSpanCapture **hold) { assert(*hold);*hold=NULL; }
static int graphics_vertices_current(const VkExec *ex,const VkExecGraphicsDraw *draw) { assert(ex&&draw);return 1; }
static void vk_exec_graphics_vertices_release(int *vertices) { assert(vertices&&!*vertices); }
#endif
static int vk_exec_graphics_pass_current(const VkExec *ex, const VkExecGraphicsPass *pass) {
    assert(ex); return pass->live;
}
static void vk_exec_graphics_pass_cancel(VkExecGraphicsPass **pass) { assert(*pass); *pass = NULL; pass_finished++; }
static void vk_exec_draw_graphics_scratch_finish(VkExecGraphicsScratch **scratch) {
    if (*scratch) { scratch_finished++; *scratch = NULL; }
}
static void vk_exec_storage_phase_cancel(void **storage) { assert(!*storage); }
static void selected_storage_writers_release(void **writers) { assert(writers && !*writers); }
static void draw_descriptor_grant_release(unsigned *grant) { assert(grant && !*grant); }
static int graphics_ubo_merges_current(const VkExec *ex,const VkExecGraphicsScratch *scratch) {
    assert(ex);(void)scratch;return 1;
}
static int device_shader_pointers_current(void *sources, uint32_t count) { assert(!sources && !count); return 1; }
static int device_storage_pointer_current(const DeviceStoragePointer *pointer) {
    assert(pointer); return 1;
}
static int device_storage_pointer_value_current(const VkExec *ex, const DeviceStoragePointer *pointer) {
    assert(ex && pointer); return pointer->prepared;
}
static void graphics_device_pointers_release(VkExecGraphicsDraw *draw) { (void)draw; assert(0); }
static void vk_pipeline_graphics_cancel(VkGraphicsPipelineWait **wait) { assert(!*wait); }
static void vk_pipeline_graphics_release(VkGraphicsPipelineUse *use) {
    if (use->revision) { pipeline_released++; use->revision = 0; }
}
#endif
static VkTextureRestore *active;
static VkExecRestoreResult progress_result;
static void *vk_dlaa_swap_img;
static struct { int feedback; } context;
static const typeof(context) *vk_ctx(void) { return &context; }
static void vk_texture_lock(void) { assert(!locked); locked=1; }
static void vk_texture_unlock(void) { assert(locked); locked=0; }
static uint64_t token_of(uint64_t handle) { assert(locked); return handle+20; }
static int vk_texture_sample_unbacked_current_locked(VkTextureReadKey key) {
    (void)key; assert(0); return 0;
}
static int vk_texture_registration_expected_locked(int logical, VkImage *exact) {
    assert(locked && logical>=1 && logical<=3 && !exact);
    if ((logical==2 && remove_restore_slot) ||
        (logical==1 && override_selection && selection_status==VK_TEXTURE_SAMPLE_ABSENT))
        return VK_TEXTURE_REGISTRATION_ABSENT;
    return VK_TEXTURE_REGISTRATION_CURRENT;
}
static int vk_texture_resolved_receipt_locked(VkTextureReadKey key, VkImage expected, void *next) {
    assert(locked && !next && key.canonical && key.registration == (uint64_t)(25+key.native_slot));
    if (key.native_slot==0) {
        sibling_checks++;
        return sibling_current && expected==images[0].image;
    }
    return expected==images[key.native_slot].image;
}
static int vk_texture_binding_receipt_locked(int slot, VkImage image, void *next) {
    (void)slot; (void)image; (void)next; assert(0); return 0;
}
static VkTextureSample ready_sample(int native) {
    return (VkTextureSample){.image=&images[native],.native_slot=native,.canonical=1,.registration=25+native};
}
static VkTextureSampleStatus vk_texture_select_sample_locked(int logical,unsigned flags,VkTextureSample *sample) {
    assert(locked && !flags && logical>=1 && logical<=3);
    int native=logical-1;
    *sample=(VkTextureSample){.native_slot=native};
    assert(locked && native>=0 && native<3);
    queries[native]++;
    if (override_selection && selection_status!=VK_TEXTURE_SAMPLE_READY) return selection_status;
    if (native==1) return VK_TEXTURE_SAMPLE_PREPARE;
    *sample=ready_sample(native);
    return VK_TEXTURE_SAMPLE_READY;
}
#if REAL_REPLAN
static VkTextureSampleStatus vk_texture_sample_prepare_locked(int native, VkTextureSample *sample) {
    assert(locked && native==0);
    canonical_refresh++;
    sibling_current=1;
    images[0].image=404;
    *sample=ready_sample(native);
    return VK_TEXTURE_SAMPLE_READY;
}
#endif
static VkTextureSampleStatus vk_texture_resolve_sample_locked(int logical, unsigned flags, VkTextureSample *sample) {
    assert(locked && logical == 1 && override_selection && flags == VK_TEXTURE_READ_REQUIRED && sample);
    return resolve_status;
}
static VkTextureRestore *vk_texture_sample_restore_capture_locked(int logical) {
    assert(locked && !active && logical==2);
    captured++; retained.logical=logical; active=&retained; return active;
}
static int vk_texture_sample_restore_current(void *ptr) {
    assert(!locked && ptr==active);
    return !remove_restore_slot;
}
static VkExecRestoreResult vk_exec_prepare_texture_restore(VkExec *ex,VkTextureRestore *exact,
    int (*current)(void *),void *arg,const VkTexImage **selected,VkResult *failure) {
    assert(!locked && ex && exact==active && arg==active && exact->logical==2);
    prepared++;
    if (!current(arg)) return VK_EXEC_RESTORE_STALE;
    if (change_sibling) sibling_current=0;
    *selected=&images[1]; *failure=-17;
    return progress_result;
}
static VkTextureSampleStatus vk_texture_sample_restore_install_locked(VkTextureRestore *exact, VkTextureSample *sample) {
    assert(locked && exact==active);
    installed++; *sample=ready_sample(1); return VK_TEXTURE_SAMPLE_READY;
}
static void vk_texture_restore_cancel(VkTextureRestore *exact) {
    if (!exact) return;
#if REAL_REPLAN
    assert(!locked);
#endif
    assert(exact==active); active=NULL; canceled++;
}
static int vk_texture_history_sample_current_locked(int logical,uint64_t registration,VkImage image) {
    (void)logical;(void)registration;(void)image;assert(0);return 0;
}
static VkTexturePresentSource *vk_texture_history_sample_retain_locked(int logical,uint64_t registration,VkImage image) {
    (void)logical;(void)registration;(void)image;assert(0);return NULL;
}
static VkTexturePresentSource *vk_texture_present_retain_image(const VkTexImage *img,VkImage expected) {
    assert(locked && img>=images && img<&images[3] && expected==img->image);
    if (refuse_native_hold) return NULL;
    int i=(int)(img-images); keeps[i]++; return &holds[i];
}
static void vk_texture_present_release(VkTexturePresentSource *hold) {
    if (!hold) return;
    assert(!locked && hold>=holds && hold<&holds[3]);
    drops[hold-holds]++;
}
static void vk_exec_graphics_failure_set(VkExecGraphicsDraw *draw,const VkExecPreparationFailure *failure) {
    if (!draw->failure.owner) draw->failure=*failure;
}
static int vk_texture_alias_sample_capture_locked(int logical, VkTextureAliasRead **alias, VkTextureSample *sample,
    VkTexImage *shape, int force, VkTextureAliasFailure *failure) {
    (void)logical; (void)alias; (void)sample; (void)shape; assert(locked && !force);
    if (refuse_alias) {
        *failure=(VkTextureAliasFailure){.phase=VK_TEXTURE_ALIAS_COVERAGE,.status=RC_REGISTRY_BLOCKED,
            .receiver=selected_range,.registration=825,.material_serial=903,.image=444,.coverage={10}};
        return -1;
    }
    return 0;
}
static int vk_texture_alias_sample_current_locked(int logical, VkTextureAliasRead *alias) {
    (void)logical; (void)alias; assert(0); return 0;
}
static void vk_texture_alias_read_cancel(VkTextureAliasRead *alias) { assert(!alias); }
static const RcInterval *vk_texture_alias_read_intervals(const VkTextureAliasRead *alias,uint32_t *count) {
    assert(alias); *count=1; return &selected_range;
}
static VkExecRestoreResult vk_exec_prepare_alias_texture_read(VkExec *ex, VkTextureAliasRead *const *aliases,
    uint32_t count, int (*current)(void *), void *scope, const VkTexImage **out) {
    (void)ex; (void)aliases; (void)count; (void)current; (void)scope; (void)out; assert(0); return VK_EXEC_RESTORE_STALE;
}
static VkImageView alias_sample_view_locked(VkTextureAliasRead *alias, const VkTexImage *image, const int *view,
    int has_view, uint16_t type) {
    (void)alias; (void)image; (void)view; (void)has_view; (void)type; assert(0); return 0;
}
static VkExecGpaSampleScope *vk_exec_gpa_sample_enter(VkExec *ex,RcRegistryPosition position) {
    (void)ex; (void)position; assert(0); return NULL;
}
static int vk_texture_sample_wait_gpa_locked(VkExec *ex,int logical) { (void)ex;(void)logical;assert(0);return 0; }
static int vk_exec_gpa_sample_leave(VkExecGpaSampleScope *scope) { (void)scope;assert(0);return 0; }
static void vk_exec_gpa_sample_cancel(VkExecGpaSampleScope *scope) { (void)scope;assert(0); }
static int gfx_shader_resources(const GfxShader *shader,int kind,const GfxShaderRes **out) {
    assert(shader && kind==GFX_RES_TEX);*out=resources;return 1;
}
static int res_view_type(int type) { return type; }
static int texture_view_key(const VkTexImage *image,const int *view,int has_view,int type,int storage,ViewKey *key) {
    (void)image;(void)view;(void)has_view;(void)type;(void)storage;(void)key;assert(0);return 0;
}
static uint32_t feedback_overlap(const VkExecTarget *color,const VkExecTarget *depth,unsigned n,const SubRange *range) {
    (void)color;(void)depth;(void)n;(void)range;assert(0);return 0;
}
static GraphicsFeedback feedback_plan_shape(const VkExecTarget *color,const VkExecTarget *depth,unsigned n,
    uint32_t overlap,uint32_t dirty,uint32_t native,int reopen,int tonemap,int mode) {
    assert(color&&depth&&n==1&&!overlap&&!dirty&&!native&&reopen&&!tonemap&&mode==VK_FEEDBACK_OFF);
    return (GraphicsFeedback){0};
}
static void rt_fatal(const char *msg) { assert(msg); abort(); }
static int cfg_bool(const char *key) { assert(key); return 0; }
static void rt_log(const char *fmt,...) { assert(fmt); }
'''

CASES = r'''
static void test(VkExecRestoreResult progress, int stale_sibling, int changed_slot, int stage) {
    static GfxShader shader, older;
    VkExec ex={0};
    VkExecGraphicsPass pass={.live=1};
    VkExecGraphicsScratch scratch={.live=1};
    VkExecGraphicsDraw draw={.read_position=position,.payload=&ex,.pass=&pass};
    int pending_stage;
    if (stage==NVN_STAGE_TASK) {
        draw.mesh=1; draw.state.vs=&older; draw.state.ts=&shader;
        ex.tex[NVN_STAGE_MESH][0]=1;
        if (stale_sibling) ex.tex[NVN_STAGE_MESH][2]=3;
        pending_stage=1;
    } else if (stage==NVN_STAGE_FS) {
        draw.state.vs=&older; draw.state.fs=&shader;
        ex.tex[NVN_STAGE_VS][0]=1;
        pending_stage=2;
    } else {
        draw.state.vs=&shader;
        ex.tex[NVN_STAGE_VS][0]=1;
        pending_stage=0;
    }
    ex.tex[stage][1]=2; ex.tex[stage][2]=3;
    VkExecGraphicsPassShape shape={.pass_ncolor=1};
    images[0].image=101;
    sibling_current=1; change_sibling=stale_sibling; remove_restore_slot=0; progress_result=progress;
    for (int i=0;i<3;i++) queries[i]=keeps[i]=drops[i]=0;
    captured=prepared=installed=canceled=sibling_checks=0;
#if REAL_REPLAN
    scratch_finished=pipeline_released=pass_finished=canonical_refresh=0;
#endif
    int prefix_count=stale_sibling ? 2 : 1;
    assert(graphics_feedback_select(&ex,&draw,&shape,0,(RcRegistryPosition){0},NULL)==VK_EXEC_GRAPHICS_NEEDS_ORDERED);
    assert(draw.sample_count==(unsigned)prefix_count && draw.sample_restore==&retained &&
           draw.restore_stage==pending_stage && draw.restore_member==1 && draw.restore_handle==2);
    assert(!locked && captured==1 && keeps[0]==1 && queries[0]==1 && !prepared);
    remove_restore_slot=changed_slot;
    VkExecGraphicsResult got=graphics_feedback_select(&ex,&draw,&shape,1,(RcRegistryPosition){0},NULL);
    assert(!locked && captured==1 && prepared==1 && keeps[0]==1 && queries[0]==1 && sibling_checks);
    if (stale_sibling) {
        // The native work already happened. Finish installing once before pruning the invalid old sibling.
        assert(installed==1 && canceled==1 && !active && keeps[1]==1 && got==VK_EXEC_GRAPHICS_INVALIDATED);
        assert(draw.failure.owner==VK_EXEC_PREPARATION_IMAGE && draw.failure.reason==VK_EXEC_PREPARATION_MAPPING &&
               draw.failure.result==got && draw.failure.role==NVN_STAGE_MESH && draw.failure.slot==1 &&
               draw.failure.detail==RC_REGISTRY_STALE);
        draw.failure=(VkExecPreparationFailure){0};
#if REAL_REPLAN
        draw.scratch=&scratch; draw.use.revision=1; draw.feedback_selected=1;
        position.ordinal++;
        assert(!vk_exec_graphics_draw_replan(&ex,draw.opcode,&ex,&draw));
        position.ordinal--;
        draw.activated=1;
        assert(!vk_exec_graphics_draw_replan(&ex,draw.opcode,&ex,&draw));
        draw.activated=0;
        assert(!drops[0] && !drops[1] && !drops[2] && !scratch_finished && !pipeline_released);
        assert(vk_exec_graphics_draw_replan(&ex,draw.opcode,&ex,&draw));
        assert(drops[0]==1 && !drops[1] && !drops[2] && draw.sample_count==2);
        assert(scratch_finished==1 && pipeline_released==1 && !draw.feedback_selected && !pass_finished);
        assert(!draw.state.vs && !draw.state.ts); // caller recomputes shader answers from the actual source
        draw.state.vs=&older; draw.state.ts=&shader;
        assert(graphics_feedback_select(&ex,&draw,&shape,1,(RcRegistryPosition){0},NULL)==VK_EXEC_GRAPHICS_READY);
        assert(draw.sample_count==4 && captured==1 && prepared==1 && installed==1 && canceled==1);
        assert(queries[0]==2 && canonical_refresh==1 && keeps[0]==2 && queries[1]==1 && keeps[1]==1);
        assert(queries[2]==2 && keeps[2]==2); // same raw handle at two distinct stage/member positions
        draw.scratch=&scratch; draw.use.revision=2;
        assert(vk_exec_graphics_draw_replan(&ex,draw.opcode,&ex,&draw));
        assert(draw.scratch==&scratch && draw.use.revision==2 && scratch_finished==1 && pipeline_released==1);
#if REAL_DRAW_POOL
        VkExecPoolGrant grant = {.held = 1, .current = 1};
        draw.pool_grant = &grant;
        assert(vk_exec_graphics_draw_replan(&ex, draw.opcode, &ex, &draw));
        assert(draw.pool_grant == &grant && draw.sample_count == 4 && draw.use.revision == 2);
        grant.current = 0;
        assert(vk_exec_graphics_draw_replan(&ex, draw.opcode, &ex, &draw));
        assert(!draw.pool_grant && !grant.held && pool_released == 1 &&
               draw.sample_count == 4 && draw.use.revision == 2);
#endif
        VkMemSpanCapture invalid_span={2};
        draw.index_hold=&invalid_span;
        pass.live=0;
        assert(!vk_exec_graphics_draw_replan(&ex,draw.opcode,&ex,&draw));
        assert(draw.pass==&pass && !pass_finished);
        draw.index.input=2;
        assert(vk_exec_graphics_draw_replan(&ex,draw.opcode,&ex,&draw));
        assert(!draw.pass && pass_finished==1 && !draw.state.vs && draw.sample_count==4);
#endif
    } else if (changed_slot || progress!=VK_EXEC_RESTORE_READY) {
        assert(got==(progress==VK_EXEC_RESTORE_STOPPED?VK_EXEC_GRAPHICS_STOPPED:VK_EXEC_GRAPHICS_UNAVAILABLE));
        assert(draw.sample_count==1 && !installed && !canceled && !keeps[1] && !queries[2]);
        if (changed_slot)
            assert(draw.failure.owner==VK_EXEC_PREPARATION_IMAGE && draw.failure.reason==VK_EXEC_PREPARATION_ORDER &&
                   draw.failure.result==got && draw.failure.role==(unsigned)stage && draw.failure.slot==2 &&
                   draw.failure.detail==VK_EXEC_RESTORE_STALE);
        else if (progress==VK_EXEC_RESTORE_FAILED)
            assert(draw.failure.reason==VK_EXEC_PREPARATION_PLACEMENT && draw.failure.detail==-17);
        else assert(!draw.failure.owner);
        vk_texture_restore_cancel(draw.sample_restore);
    } else {
        assert(got==VK_EXEC_GRAPHICS_READY && draw.sample_count==3 && !draw.sample_restore);
        assert(installed==1 && keeps[1]==1 && keeps[2]==1 && queries[2]==1);
        assert(draw.samples[1].handle==2 && draw.samples[1].image.image==202 && draw.samples[1].sample.registration==26);
    }
    assert(canceled==1 && !active);
    for (uint32_t i=0;i<draw.sample_count;i++) vk_texture_present_release(draw.samples[i].hold);
    for (int i=0;i<3;i++) assert(keeps[i]==drops[i]);
    free(draw.samples);
    (void)scratch;
}

#if REAL_REPLAN
static void test_pointer_replan(void) {
    VkExec ex = {0};
    VkMemSpanCapture target = {2};
    DeviceStoragePointer pointer = {.prepared=1,.output={.native=&target,.span={1},.mapped=malloc(8)}};
    assert(pointer.output.mapped);
    VkExecGraphicsDraw draw = {.read_position=position,.payload=&ex,.pointer_sources=&pointer,
        .pointer_count=1,.pointer_outputs_ready=1};
    assert(vk_exec_graphics_draw_replan(&ex,draw.opcode,&ex,&draw));
    assert(draw.pointer_sources==&pointer&&draw.pointer_count==1&&pointer.prepared);
    assert(!pointer.output.native&&!pointer.output.mapped&&!draw.pointer_outputs_ready);
}

static void test_fallback_replan(void) {
    VkExec ex = {0};
    VkExecGraphicsPass pass = {.live = 1};
    VkExecGraphicsScratch final = {1}, task = {1}, mesh = {1}, cohort = {1};
    MfbDraw *fallback = malloc(sizeof *fallback);
    assert(fallback);
    *fallback = (MfbDraw){.task.scratch = &task, .mesh.scratch = &mesh, .scratch_owner = &cohort};
    VkExecGraphicsDraw draw = {.read_position = position, .payload = &ex, .pass = &pass,
        .fallback = fallback, .scratch = &final, .use.revision = 1, .feedback_selected = 1};
    scratch_finished = pipeline_released = pass_finished = 0;
#if REAL_DRAW_POOL
    VkExecPoolGrant pool = {.held = 1, .current = 1};
    draw.pool_grant = &pool;
    pool_released = 0;
#endif
    draw.activated = 1;
    assert(!vk_exec_graphics_draw_replan(&ex, draw.opcode, &ex, &draw));
    assert(draw.fallback == fallback && !scratch_finished);
    draw.activated = 0;
    assert(vk_exec_graphics_draw_replan(&ex, draw.opcode, &ex, &draw));
    assert(!draw.fallback && !draw.scratch && !draw.feedback_selected && draw.pass == &pass);
    assert(scratch_finished == 4 && pipeline_released == 1 && !pass_finished);
#if REAL_DRAW_POOL
    assert(!draw.pool_grant && !pool.held && pool_released == 1);
#endif
}
#endif

static void test_sample_refusal(VkTextureSampleStatus select, VkTextureSampleStatus resolve, int alias, int no_hold,
    VkExecGraphicsResult expected, VkExecPreparationReason reason, int detail) {
    static GfxShader shader;
    VkExec ex={0};
    VkExecGraphicsPassShape shape={.pass_ncolor=1};
    VkExecGraphicsDraw draw={.state.fs=&shader};
    ex.tex[NVN_STAGE_FS][0]=1;
    override_selection=1; selection_status=select; resolve_status=resolve; refuse_alias=alias;
    refuse_native_hold=no_hold; sibling_current=1;
    assert(graphics_feedback_select(&ex,&draw,&shape,1,(RcRegistryPosition){0},NULL)==expected);
    if (select==VK_TEXTURE_SAMPLE_ABSENT) {
        assert(draw.sample_count==1 && draw.samples[0].sample.historical==VK_TEXTURE_REGISTRATION_ABSENT &&
               !draw.samples[0].image.image && !draw.samples[0].hold);
        free(draw.samples);
    } else assert(!draw.sample_count);
    if (expected!=VK_EXEC_GRAPHICS_READY) {
        assert(draw.failure.owner==VK_EXEC_PREPARATION_IMAGE && draw.failure.reason==reason &&
               draw.failure.result==expected && draw.failure.role==NVN_STAGE_FS && draw.failure.slot==1 &&
               draw.failure.detail==detail);
        assert(draw.failure.range.mapping==(alias?selected_range.mapping:0));
        if (alias) assert(draw.failure.registration==825 && draw.failure.material_serial==903 &&
                          draw.failure.image==444 && draw.failure.coverage.gate==10);
    } else assert(!draw.failure.owner);
    override_selection=refuse_alias=refuse_native_hold=0;
}

int main(void) {
    test_sample_refusal(VK_TEXTURE_SAMPLE_ABSENT,0,0,0,VK_EXEC_GRAPHICS_READY,0,0);
    test_sample_refusal(VK_TEXTURE_SAMPLE_UNAVAILABLE,0,0,0,VK_EXEC_GRAPHICS_UNAVAILABLE,
        VK_EXEC_PREPARATION_PLACEMENT,VK_TEXTURE_SAMPLE_UNAVAILABLE);
    test_sample_refusal(VK_TEXTURE_SAMPLE_FALLBACK,VK_TEXTURE_SAMPLE_GONE,0,0,VK_EXEC_GRAPHICS_UNAVAILABLE,
        VK_EXEC_PREPARATION_MAPPING,VK_TEXTURE_SAMPLE_GONE);
    test_sample_refusal(VK_TEXTURE_SAMPLE_FALLBACK,VK_TEXTURE_SAMPLE_DEFERRED,0,0,VK_EXEC_GRAPHICS_COMPAT,
        VK_EXEC_PREPARATION_ORDER,VK_TEXTURE_SAMPLE_DEFERRED);
    test_sample_refusal(VK_TEXTURE_SAMPLE_FALLBACK,0,1,0,VK_EXEC_GRAPHICS_UNAVAILABLE,
        VK_EXEC_PREPARATION_ORDER,RC_REGISTRY_BLOCKED);
    test_sample_refusal(VK_TEXTURE_SAMPLE_READY,0,0,1,VK_EXEC_GRAPHICS_UNAVAILABLE,
        VK_EXEC_PREPARATION_PLACEMENT,RC_REGISTRY_STALE);
    test(VK_EXEC_RESTORE_FAILED,0,0,NVN_STAGE_TASK);
    test(VK_EXEC_RESTORE_READY,1,0,NVN_STAGE_TASK);
    test(VK_EXEC_RESTORE_READY,0,0,NVN_STAGE_FS);
    test(VK_EXEC_RESTORE_READY,0,0,NVN_STAGE_VS);
    test(VK_EXEC_RESTORE_READY,0,0,NVN_STAGE_TASK);
    test(VK_EXEC_RESTORE_READY,0,1,NVN_STAGE_FS);
    test(VK_EXEC_RESTORE_STOPPED,0,0,NVN_STAGE_VS);
#if REAL_REPLAN
    test_fallback_replan();
    test_pointer_replan();
#endif
    puts("ordered sample restore: same-position replan, exact stages and members, one installation and stop passed");
}
'''

names = ["graphics_sample_shape_current", "graphics_sample_admit"]
real_replan = "int vk_exec_graphics_draw_replan(" in DRAW
if real_replan:
    names += ["graphics_log_sample"]
names += ["graphics_stale_sample", "graphics_sample_prefix_current", "graphics_sample_release"]
if real_replan:
    names += ["graphics_prune_samples", "vk_exec_graphics_draw_replan"]
names += ["image_alias_preparation_reason", "graphics_sample_failure", "graphics_sample_prefix_prepared", "graphics_restore_sample", "graphics_select_sample_locked"]
if real_replan:
    names += ["graphics_retained_sample", "graphics_sample_wait"]
names += ["graphics_keep_sample", "graphics_alias_samples_current", "graphics_prepare_alias_samples",
          "graphics_stage_samples", "graphics_direct_samples_select", "graphics_feedback_select"]
real_draw_pool = "VkExecPoolGrant *pool_grant;" in DRAW
real_vertex_input = "static int graphics_vertices_record(" in DRAW
source = (f"#define REAL_REPLAN {int(real_replan)}\n#define REAL_DRAW_POOL {int(real_draw_pool)}\n"
          f"#define REAL_VERTEX_INPUT {int(real_vertex_input)}\n") + PREFIX + "\n".join(function(DRAW, name) for name in names) + CASES
layout = (Path(__file__).resolve().parents[1] / "runtime/vk_texture_alias_bytes.h").read_text()
view_test = r"""
#include <assert.h>
#include <stdint.h>
typedef struct { unsigned levels,layers; } VkTexImage;
typedef struct { unsigned set_levels,set_layers,base_level,nlevels,min_layer,nlayers; } view_t;
typedef struct { uint32_t aspectMask,mipLevel,baseArrayLayer,layerCount; } VkImageSubresourceLayers;
typedef struct { uint32_t aspectMask,baseMipLevel,levelCount,baseArrayLayer,layerCount; } VkImageSubresourceRange;
typedef struct { uint64_t bufferOffset; VkImageSubresourceLayers imageSubresource; } VkBufferImageCopy;
typedef struct { VkBufferImageCopy copy; uint32_t rows,row_bytes,slices; } VkTextureAliasPlane;
typedef struct { VkTextureAliasPlane planes[8]; uint64_t bytes; uint32_t count; } VkTextureAliasLayout;
enum { VK_IMAGE_ASPECT_COLOR_BIT = 1, VK_IMAGE_ASPECT_DEPTH_BIT = 2 };
""" + "\n".join(function(layout, name) for name in ("texture_alias_selected_planes", "texture_alias_view_covered")) + r"""
int main(void) {
    const VkTexImage image = {.levels=3,.layers=2};
    const VkTextureAliasLayout all = {.count=6,.bytes=96,.planes={
        {{0, {1,0,0,1}},1,16,1}, {{16, {1,0,1,1}},1,16,1},
        {{32, {1,1,0,1}},1,16,1}, {{48, {1,1,1,1}},1,16,1},
        {{64, {1,2,0,1}},1,16,1}, {{80, {1,2,1,1}},1,16,1}
    }};
    const view_t view = {.set_levels=1,.base_level=1,.nlevels=2,.set_layers=1,.min_layer=1,.nlayers=1};
    VkTextureAliasLayout selected = all;
    assert(texture_alias_selected_planes(&view,&image,&selected) && selected.count==2 && selected.bytes==96);
    assert(selected.planes[0].copy.bufferOffset==48 && selected.planes[1].copy.bufferOffset==80);
    assert(texture_alias_view_covered((VkImageSubresourceRange){1,1,2,1,1},&selected));
    assert(texture_alias_view_covered((VkImageSubresourceRange){1,2,1,1,1},&selected));
    assert(!texture_alias_view_covered((VkImageSubresourceRange){1,0,2,1,1},&selected));
    assert(!texture_alias_view_covered((VkImageSubresourceRange){1,1,2,0,2},&selected));
    assert(!texture_alias_view_covered((VkImageSubresourceRange){2,1,2,1,1},&selected));
    assert(!texture_alias_view_covered((VkImageSubresourceRange){1,1,UINT32_MAX,1,0},&selected));
    const view_t malformed = {.set_layers=1,.min_layer=2};
    assert(!texture_alias_selected_planes(&malformed,&image,&selected));
}
"""
cc = Path(os.environ["CC"])
env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
with tempfile.TemporaryDirectory(prefix="ordered-sample-restore-") as directory:
    c = Path(directory) / "check.c"
    exe = c.with_suffix(".exe")
    for code in (source, view_test):
        c.write_text(code)
        subprocess.run([str(cc), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fsanitize-trap=all", str(c), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True, timeout=20)
