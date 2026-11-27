"""Exercise ordinary fixed compute texture selection at the dispatched operation's read."""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

TESTS = Path(__file__).resolve().parent
function = runpy.run_path(str(TESTS / "ordered_graphics_feedback_check.py"))["function"]
DRAW = Path(os.environ.get("DIRECT_COMPUTE_SAMPLE_SOURCE", TESTS.parent / "runtime/vk_exec_draw.c")).read_text(encoding="utf-8")

PREFIX = r'''
#include <stdint.h>
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
enum { NVN_STAGE_CS, GFX_STAGE_CS, GFX_RES_TEX, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
       VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, VK_IMAGE_VIEW_TYPE_3D, VK_IMAGE_TYPE_2D,
       VK_TEXTURE_READ_FORCE_COMPAT=1, VK_TEXTURE_READ_REQUIRED=2, RC_BUDGET_BUFFER=1, VK_SUCCESS=0 };
#define NVN_HANDLE_TEX(h) ((int)(h))
#define VK_NULL_HANDLE 0
typedef uint64_t VkImage;
typedef int VkResult;
typedef struct { uint64_t scene,ordinal; } RcRegistryPosition;
typedef struct {int type,slot,pool,exact;} GfxShaderRes;
typedef struct {int type,skip;VkImage image;} VkTexImage;
typedef struct {const VkTexImage *image;uint64_t registration;int native_slot,historical,canonical,projected;} VkTextureSample;
typedef enum {VK_TEXTURE_SAMPLE_READY,VK_TEXTURE_SAMPLE_PREPARE,VK_TEXTURE_SAMPLE_FALLBACK,VK_TEXTURE_SAMPLE_DEFERRED,
    VK_TEXTURE_SAMPLE_UNAVAILABLE,VK_TEXTURE_SAMPLE_ABSENT,VK_TEXTURE_SAMPLE_GONE,VK_TEXTURE_SAMPLE_CANONICAL_REFUSED,
    VK_TEXTURE_SAMPLE_UNBACKED} VkTextureSampleStatus;
enum { VK_TEXTURE_REGISTRATION_ABSENT=-1, VK_TEXTURE_REGISTRATION_EXACT=1 };
typedef enum { VK_EXEC_GRAPHICS_READY,VK_EXEC_GRAPHICS_INVALIDATED,VK_EXEC_GRAPHICS_UNAVAILABLE,
               VK_EXEC_GRAPHICS_NEEDS_ORDERED } VkExecGraphicsResult;
typedef struct {int live;} VkTextureAliasRead, VkTexturePresentSource, VkExecGpaSampleScope, RcBudgetTicket;
typedef struct {const void *shader;const GfxShaderRes *resource;int stage,member;uint64_t handle,token;
                VkTextureSample sample;VkTexImage image;VkTextureAliasRead *alias;VkTexturePresentSource *hold;} GraphicsSample;
typedef struct {const GfxShaderRes *res;int kind, stage, type, count;} VkPipeBinding;
typedef struct {uint32_t n_bindings;VkPipeBinding bindings[4];} VkPipeInfo;
typedef struct {const VkPipeInfo *info;RcRegistryPosition read;RcBudgetTicket budget;uint32_t capacity,count;
                GraphicsSample entries[];} ComputeSamples;
typedef struct { const GfxShaderRes *resource; int sampled; uint64_t handle;} EffectImageCapture;
typedef struct {ComputeSamples *samples;uint32_t count;EffectImageCapture images[1];} VkExecDispatchImages;
typedef struct {VkExecDispatchImages *selection;const VkPipeInfo *info;RcRegistryPosition read_position;const void *shader;} VkExecDispatch;
typedef struct {uint64_t fence,tex[1][128];struct {int mo_ovr_on;} *dc;} VkExec;
#if PREVIOUS_UNIFORM_GATE
static int dispatch_needs_sample_cohort(const VkExec *ex,const VkExecDispatch *dispatch){assert(ex&&dispatch);return 0;}
#endif
static int lock_count, reports, failure, allocations, releases, all_current, aged;
static void *vk_dlaa_swap_img;
static VkTextureAliasRead raw_receipt={1};
static VkTexturePresentSource resident={1}, historical={1};
static const VkTexImage image={.image=77};
static RcRegistryPosition read={9,10};
static void vk_texture_lock(void){assert(!lock_count++);}
static void vk_texture_unlock(void){assert(lock_count--==1);}
static int vk_texture_deferred(void){return 0;}
static void vk_texture_deferred_take(void){abort();}
static int vk_replay_metadata_allocate(size_t bytes,int clear,int producer,RcBudgetTicket *budget,void **out){
    assert(bytes && clear && producer==RC_BUDGET_BUFFER);*out=calloc(1,bytes);assert(*out);++allocations;budget->live=1;return VK_SUCCESS;
}
static RcRegistryPosition vk_exec_resource_position(void){return read;}
static int rc_registry_position_compare(RcRegistryPosition a,RcRegistryPosition b){return a.scene!=b.scene || a.ordinal!=b.ordinal;}
static int graphics_sample_shape_current(const GraphicsSample *sample){assert(sample&&lock_count);return all_current;}
static int twin_compare_resource(const GfxShaderRes *resource){return resource->type==98;}
static int res_view_type(int type){return type;}
static uint64_t token_of(uint64_t handle){assert(handle);return handle+100;}
static VkTexturePresentSource *vk_texture_present_retain_image(const VkTexImage *selected,VkImage chosen){
    assert(selected==&image&&chosen==image.image);return &resident;
}
static VkTexturePresentSource *vk_texture_history_sample_retain_locked(int logical,uint64_t registration,VkImage chosen) {
    assert(aged && logical==17 && registration==70 && chosen==image.image);
    return &historical;
}
static VkTextureSampleStatus graphics_select_sample_locked(int logical,unsigned flags,VkTextureSample *sample,
    VkTextureAliasRead **alias,VkTexImage *shape,void *failure_out) {
    assert(lock_count && !flags && !failure_out);++reports;
    if (logical==15) return failure ? VK_TEXTURE_SAMPLE_UNAVAILABLE : VK_TEXTURE_SAMPLE_ABSENT;
    if (logical==16) {*alias=&raw_receipt;shape->image=0;sample->registration=77;return VK_TEXTURE_SAMPLE_READY;}
    assert(logical==17);sample->image=&image;
    if(aged) {
        sample->historical=VK_TEXTURE_REGISTRATION_EXACT;sample->native_slot=-1;sample->registration=70;
    } else {
        sample->canonical=1;sample->registration=78;
    }
    return VK_TEXTURE_SAMPLE_READY;
}
static VkTextureSampleStatus vk_texture_resolve_sample_locked(int slot,unsigned flags,VkTextureSample *out){
    (void)slot;(void)flags;(void)out;abort();
}
static int graphics_sample_wait(VkExec *ex,int logical,RcRegistryPosition attempted,VkExecGpaSampleScope **pending){
    (void)ex;(void)logical;(void)attempted;(void)pending;abort();
}
static void compute_samples_release(ComputeSamples **out){assert((*out)->budget.live);++releases;free(*out);*out=NULL;}
'''

CASES = r'''
int main(void) {
    const GfxShaderRes ordinary={.slot=4}, compare={.slot=7,.type=98}, explicit={.slot=8};
    const VkPipeInfo info={.n_bindings=3,.bindings={{&ordinary,GFX_RES_TEX,GFX_STAGE_CS,100,3},
        {&compare,GFX_RES_TEX,GFX_STAGE_CS,100,1},{&explicit,GFX_RES_TEX,GFX_STAGE_CS,100,1}}};
    VkExecDispatchImages selection={.count=1,.images={{&explicit,1,5}}};
    VkExecDispatch dispatch={.selection=&selection,.info=&info,.read_position=read};
    VkExec ex={.fence=read.scene,.tex={{[4]=16,[5]=17,[6]=15,[7]=99,[8]=5}}};
    __typeof__(*ex.dc) ctx={0};ex.dc=&ctx;
    all_current=1;
    const RcRegistryPosition none={0};
    assert(compute_samples_select(&ex,&dispatch,none,NULL)==VK_EXEC_GRAPHICS_READY);
    // There are no bound UBOs. Ordinary adjacent members still select their actual provider or absence.
    assert(allocations==1 && reports==3 && selection.samples->count==3);
    const GraphicsSample *samples=selection.samples->entries;
    assert(samples[0].alias==&raw_receipt && !samples[0].image.image && samples[0].member==0);
    assert(samples[1].hold==&resident && samples[1].image.image==77 && samples[1].member==1);
    assert(samples[2].sample.historical==VK_TEXTURE_REGISTRATION_ABSENT && samples[2].member==2);
    assert(compute_samples_select(&ex,&dispatch,none,NULL)==VK_EXEC_GRAPHICS_READY);
    assert(reports==3 && allocations==1); // Retry uses already selected input, no lookup or new lease.
    read.ordinal+=2;
    assert(compute_samples_select(&ex,&dispatch,none,NULL)==VK_EXEC_GRAPHICS_INVALIDATED && !selection.samples);
    read=dispatch.read_position;
    failure=1;
    assert(compute_samples_select(&ex,&dispatch,none,NULL)==VK_EXEC_GRAPHICS_UNAVAILABLE && !selection.samples);
    assert(allocations==2 && reports==6 && releases==2 && !lock_count);
    failure=0;aged=1;
    assert(compute_samples_select(&ex,&dispatch,none,NULL)==VK_EXEC_GRAPHICS_READY);
    const GraphicsSample *old=&selection.samples->entries[1];
    assert(old->hold==&historical && old->sample.historical==VK_TEXTURE_REGISTRATION_EXACT &&
           old->sample.native_slot==-1 && old->sample.registration==70);
    compute_samples_release(&selection.samples);
    puts("Direct compute: raw receipt, current and historical custody, absence, specialty, retry and refusal passed");
}
'''

names = ("compute_samples_current_locked", "compute_sample_members", "compute_sample_selected", "compute_samples_select")
source = f"#define PREVIOUS_UNIFORM_GATE {int('dispatch_needs_sample_cohort(' in DRAW)}\n" + PREFIX + "\n".join(function(DRAW, name) for name in names) + CASES
cc = Path(os.environ["CC"])
env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ["PATH"])
with tempfile.TemporaryDirectory(prefix="direct-compute-sample-") as temporary:
    c = Path(temporary) / "check.c"
    exe = c.with_suffix(".exe")
    c.write_text(source, encoding="utf-8")
    subprocess.run([str(cc), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    "-fsanitize-trap=all", str(c), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
