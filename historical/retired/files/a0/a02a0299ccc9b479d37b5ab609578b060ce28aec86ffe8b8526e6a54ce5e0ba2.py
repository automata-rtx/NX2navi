"""Exercise the required draw's real sampled-member continuation and exact sibling checks."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests"))
from ordered_graphics_feedback_check import function


DRAW = Path(__file__).with_name("vk_exec_draw.c").read_text()

PREFIX = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum { NVN_STAGE_VS = 0, NVN_STAGE_FS = 1, NVN_STAGE_TASK = 6, NVN_STAGE_MESH = 7,
       VK_FEEDBACK_OFF = 0, GFX_RES_TEX, VK_IMAGE_TYPE_2D = 0,
       VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_3D, VK_TEXTURE_REGISTRATION_CURRENT = 0,
       VK_TEXTURE_REGISTRATION_EXACT = 1, VK_TEXTURE_REGISTRATION_ABSENT = -1 };
#define NVN_HANDLE_TEX(h) ((int)(h))
#define VK_NULL_HANDLE 0
typedef uint64_t VkImage;
typedef int VkResult;
typedef struct { VkImage image; int skip, type; } VkTexImage;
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
typedef struct { unsigned id; } VkExecGpaSampleScope;
typedef struct { unsigned image; } VkTexturePresentSource;
typedef struct { unsigned logical; } VkTextureRestore;
typedef struct { uint64_t registration; int native_slot, canonical; } VkTextureReadKey;
typedef struct {
    const VkTexImage *image;
    int view, has_view, native_slot, historical, canonical;
    uint64_t registration;
} VkTextureSample;
typedef struct { VkImage image; uint32_t level0, levels, layer0, layers; } ViewKey;
typedef struct { VkImage image; uint32_t l0, l1, a0, a1; } SubRange;
typedef enum { VK_TEXTURE_SAMPLE_READY, VK_TEXTURE_SAMPLE_PREPARE, VK_TEXTURE_SAMPLE_FALLBACK,
    VK_TEXTURE_SAMPLE_ABSENT, VK_TEXTURE_SAMPLE_CANONICAL_REFUSED } VkTextureSampleStatus;
typedef enum { VK_EXEC_GRAPHICS_READY, VK_EXEC_GRAPHICS_COMPAT, VK_EXEC_GRAPHICS_NEEDS_ORDERED,
    VK_EXEC_GRAPHICS_UNAVAILABLE, VK_EXEC_GRAPHICS_STOPPED } VkExecGraphicsResult;
typedef enum { VK_EXEC_RESTORE_READY, VK_EXEC_RESTORE_STOPPED, VK_EXEC_RESTORE_STALE,
    VK_EXEC_RESTORE_FAILED } VkExecRestoreResult;
enum { OP_DRAW_MESH_IND = 8, VK_TEXTURE_READ_REQUIRED = 1, VK_TEXTURE_READ_FORCE_COMPAT = 2 };
typedef struct {
    const GfxShaderRes *resource;
    uint64_t handle, token;
    VkTextureSample sample;
    VkTexImage image;
    VkTexturePresentSource *hold;
} GraphicsSample;
typedef struct {
    GraphicsSample *samples;
    uint32_t sample_count;
    uint64_t scene;
    VkTextureRestore *sample_restore;
    uint64_t restore_handle;
    uint32_t selected_overlap;
    int restore_stage, restore_resource, restore_member, mesh;
    VkPipeState state;
    GraphicsFeedback feedback;
    uint32_t opcode;
} VkExecGraphicsDraw;

static const GfxShaderRes resources[] = {{.slot=0,.count=3}};
static VkTexImage images[] = {{101,0,0}, {202,0,0}, {303,0,0}};
static VkTexturePresentSource holds[3];
static VkTextureRestore retained;
static int locked, sibling_current, change_sibling, remove_restore_slot;
static unsigned queries[3], keeps[3], captured, prepared, installed, canceled, sibling_checks;
static VkTextureRestore *active;
static VkExecRestoreResult progress_result;
static void *vk_dlaa_swap_img;
static struct { int feedback; } context;
static const typeof(context) *vk_ctx(void) { return &context; }
static void vk_texture_lock(void) { assert(!locked); locked=1; }
static void vk_texture_unlock(void) { assert(locked); locked=0; }
static uint64_t token_of(uint64_t handle) { assert(locked); return handle+20; }
static int registered_slot_locked(int logical) { assert(locked); return logical-1; }
static int vk_texture_registration_expected_locked(int logical, VkImage *exact) {
    assert(locked && logical>=1 && logical<=3 && !exact);
    return logical==2 && remove_restore_slot ? VK_TEXTURE_REGISTRATION_ABSENT : VK_TEXTURE_REGISTRATION_CURRENT;
}
static int vk_texture_resolved_receipt_locked(VkTextureReadKey key, VkImage expected, void *next) {
    assert(locked && !next && key.canonical && key.registration == (uint64_t)(25+key.native_slot));
    assert(expected==images[key.native_slot].image);
    if (key.native_slot==0) { sibling_checks++; return sibling_current; }
    return 1;
}
static int vk_texture_binding_receipt_locked(int slot, VkImage image, void *next) {
    (void)slot; (void)image; (void)next; assert(0); return 0;
}
static VkTextureSample ready_sample(int native) {
    return (VkTextureSample){.image=&images[native],.native_slot=native,.canonical=1,.registration=25+native};
}
static VkTextureSampleStatus vk_texture_sample_query_locked(int native, VkTextureSample *sample) {
    assert(locked && native>=0 && native<3);
    queries[native]++;
    if (native==1) return VK_TEXTURE_SAMPLE_PREPARE;
    *sample=ready_sample(native);
    return VK_TEXTURE_SAMPLE_READY;
}
static VkTextureSampleStatus vk_texture_resolve_sample_locked(int logical, unsigned flags, VkTextureSample *sample) {
    (void)logical; (void)flags; (void)sample; assert(0); return VK_TEXTURE_SAMPLE_FALLBACK;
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
    assert(locked && exact==active && sibling_current);
    installed++; *sample=ready_sample(1); return VK_TEXTURE_SAMPLE_READY;
}
static void vk_texture_restore_cancel(VkTextureRestore *exact) {
    assert(exact==active); active=NULL; canceled++;
}
static VkTexturePresentSource *vk_texture_present_retain_image(const VkTexImage *img,VkImage expected) {
    assert(locked && img>=images && img<&images[3] && expected==img->image);
    int i=(int)(img-images); keeps[i]++; return &holds[i];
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
static void rt_log(const char *fmt,...) { assert(fmt); }
'''

CASES = r'''
static void test(VkExecRestoreResult progress,int stale_sibling,int changed_slot,int stage) {
    static GfxShader shader,older;
    VkExec ex={0};
    VkExecGraphicsDraw draw={0};
    int pending_stage;
    if(stage==NVN_STAGE_TASK){
        draw.mesh=1;draw.state.vs=&older;draw.state.ts=&shader;
        ex.tex[NVN_STAGE_MESH][0]=1;
        pending_stage=1;
    }else if(stage==NVN_STAGE_FS){
        draw.state.vs=&older;draw.state.fs=&shader;
        ex.tex[NVN_STAGE_VS][0]=1;
        pending_stage=2;
    }else{
        draw.state.vs=&shader;
        ex.tex[NVN_STAGE_VS][0]=1;
        pending_stage=0;
    }
    ex.tex[stage][1]=2;ex.tex[stage][2]=3;
    VkExecGraphicsPassShape shape={.pass_ncolor=1};
    sibling_current=1;change_sibling=stale_sibling;remove_restore_slot=0;progress_result=progress;
    for(int i=0;i<3;i++) queries[i]=keeps[i]=0;
    captured=prepared=installed=canceled=sibling_checks=0;
    assert(graphics_feedback_select(&ex,&draw,&shape,0,(RcRegistryPosition){0},NULL)==VK_EXEC_GRAPHICS_NEEDS_ORDERED);
    assert(draw.sample_count==1 && draw.sample_restore==&retained && draw.restore_stage==pending_stage &&
           draw.restore_member==1 && draw.restore_handle==2);
    assert(!locked && captured==1 && keeps[0]==1 && queries[0]==1 && !queries[2] && !prepared);
    remove_restore_slot=changed_slot;
    VkExecGraphicsResult got=graphics_feedback_select(&ex,&draw,&shape,1,(RcRegistryPosition){0},NULL);
    assert(!locked && captured==1 && prepared==1 && keeps[0]==1 && queries[0]==1 && sibling_checks);
    if(stale_sibling || changed_slot || progress!=VK_EXEC_RESTORE_READY){
        assert(got==(progress==VK_EXEC_RESTORE_STOPPED?VK_EXEC_GRAPHICS_STOPPED:VK_EXEC_GRAPHICS_UNAVAILABLE));
        assert(draw.sample_count==1 && !installed && !canceled && !keeps[1] && !queries[2]);
        vk_texture_restore_cancel(draw.sample_restore);
    }else{
        assert(got==VK_EXEC_GRAPHICS_READY && draw.sample_count==3 && !draw.sample_restore);
        assert(installed==1 && keeps[1]==1 && keeps[2]==1 && queries[2]==1);
        assert(draw.samples[1].handle==2 && draw.samples[1].image.image==202 && draw.samples[1].sample.registration==26);
    }
    assert(canceled==1 && !active);
    free(draw.samples);
}
int main(void) {
    test(VK_EXEC_RESTORE_READY,0,0,NVN_STAGE_FS);
    test(VK_EXEC_RESTORE_READY,0,0,NVN_STAGE_VS);
    test(VK_EXEC_RESTORE_READY,0,0,NVN_STAGE_TASK);
    test(VK_EXEC_RESTORE_READY,1,0,NVN_STAGE_TASK);
    test(VK_EXEC_RESTORE_READY,0,1,NVN_STAGE_FS);
    test(VK_EXEC_RESTORE_STOPPED,0,0,NVN_STAGE_VS);
    puts("ordered sample restore: exact array member, retained sibling, stale input and stop passed");
}
'''

names = ("graphics_sample_shape_current", "graphics_sample_admit", "graphics_sample_prefix_current",
         "graphics_restore_sample", "graphics_sample_query_locked", "graphics_stage_samples", "graphics_feedback_select")
source = PREFIX + "\n".join(function(DRAW, name) for name in names) + CASES
cc = Path(os.environ["CC"])
env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
with tempfile.TemporaryDirectory(prefix="ordered-sample-restore-") as directory:
    c = Path(directory) / "check.c"
    exe = c.with_suffix(".exe")
    c.write_text(source)
    subprocess.run([str(cc), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-fsanitize-trap=all", str(c), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True, timeout=20)
