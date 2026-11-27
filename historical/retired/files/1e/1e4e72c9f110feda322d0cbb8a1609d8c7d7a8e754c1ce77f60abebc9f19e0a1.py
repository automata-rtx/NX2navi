"""Exercise selected sampled GPA deferral at the original mixed-UBO compute read."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def function(source, name):
    match = re.search(r"^(?:static )?[A-Za-z_][\w \t*]*\b" + re.escape(name) + r"\([^;{}]*\)\s*\{", source, re.M)
    assert match, name
    end, depth = match.end(), 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


PREFIX = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "resource_core_registry.h"
enum { GFX_RES_UBO, GFX_RES_TEX, GFX_STAGE_CS = 5, NVN_STAGE_CS = 3 };
enum { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER };
enum { VK_TEXTURE_READ_REQUIRED = 1, VK_TEXTURE_READ_FORCE_COMPAT = 2, VK_IMAGE_VIEW_TYPE_3D = 3,
       VK_IMAGE_TYPE_2D = 2, VK_NULL_HANDLE = 0 };
enum { VK_SUCCESS, RC_BUDGET_BUFFER, PW_OP, RECORDING_RESOURCE_UNAVAILABLE };
typedef int VkResult, VkUsnapResolveResult;
enum { VK_USNAP_RESOLVE_ORDERED_PRODUCER, VK_USNAP_RESOLVE_SOURCE_ADVANCED };
typedef enum { VK_TEXTURE_SAMPLE_READY, VK_TEXTURE_SAMPLE_PREPARE, VK_TEXTURE_SAMPLE_FALLBACK,
    VK_TEXTURE_SAMPLE_DEFERRED, VK_TEXTURE_SAMPLE_UNAVAILABLE, VK_TEXTURE_SAMPLE_ABSENT,
    VK_TEXTURE_SAMPLE_GONE, VK_TEXTURE_SAMPLE_CANONICAL_REFUSED } VkTextureSampleStatus;
typedef enum { VK_EXEC_GRAPHICS_READY, VK_EXEC_GRAPHICS_NEEDS_ORDERED, VK_EXEC_GRAPHICS_INVALIDATED,
    VK_EXEC_GRAPHICS_UNAVAILABLE, VK_EXEC_GRAPHICS_STOPPED } VkExecGraphicsResult;
typedef enum { VK_EXEC_DISPATCH_NATIVE, VK_EXEC_DISPATCH_STOPPED } VkExecDispatchResult;
typedef enum { VK_SYNC_PROGRESS_COMPLETE, VK_SYNC_PROGRESS_STOPPED, VK_SYNC_PROGRESS_STOPPED_AFTER_CUT } VkSyncProgressResult;
typedef struct { int token; } RcBudgetTicket;
typedef struct { int image, skip, type; } VkTexImage;
typedef struct { int token; } VkTextureAliasRead;
typedef struct { int token; } VkTexturePresentSource;
typedef struct { int token; } GfxShader;
typedef struct { int slot, pool, exact, type; } GfxShaderRes;
typedef struct { int kind, stage, type; const GfxShaderRes *res; uint32_t count; } VkPipeBinding;
typedef struct { uint32_t n_bindings; const VkPipeBinding *bindings; int pool; } VkPipeInfo;
typedef struct { uint64_t addr, size; } p_bind_buf;
typedef struct { int mo_ovr_on; } DrawCtx;
typedef struct { DrawCtx *dc; uint64_t fence, resource_next, resource_op;
    p_bind_buf ubo[8][18]; uint64_t tex[8][128];
} VkExec;
typedef struct { const VkTexImage *image; int historical, canonical, registration; } VkTextureSample;
typedef struct { const GfxShader *shader; const GfxShaderRes *resource; uint64_t handle, token;
    VkTextureSample sample; VkTexImage image; VkTexturePresentSource *hold; VkTextureAliasRead *alias;
    int stage, member;
} GraphicsSample;
typedef struct ComputeSamples { RcRegistryPosition read; RcBudgetTicket budget; const VkPipeInfo *info;
    uint32_t count, capacity; GraphicsSample entries[];
} ComputeSamples;
typedef struct { int sampled; const GfxShaderRes *resource; uint64_t handle; } EffectImageCapture;
typedef struct { ComputeSamples *samples; uint32_t count; EffectImageCapture *images; } VkExecDispatchImages;
typedef struct { const VkPipeInfo *info; RcRegistryPosition read_position; const GfxShader *shader;
    VkExecDispatchImages *selection; uint64_t program_serial;
    struct { VkResult refusal; uint32_t refused_set; } descriptors;
} VkExecDispatch;
typedef struct { int active, requested; } VkExecGpaSampleScope;
typedef struct { int op; } op_hdr;
static struct { uint64_t ubo_max, ubo_align; } LIM = {4096, 64};
static struct { int drained, out; } Q;
static VkExec *recorder;
static VkExecGpaSampleScope scope;
static const RcRegistryPosition original_read = {1,20};
static VkTexImage image = {.image=701,.type=2};
static VkTexturePresentSource retained = {1};
static int vk_dlaa_swap_img, recording_failed, locked, held, allocations, frees;
static int texture_deferred, producer_pending=1, settled, requests, selects, dispatch_preparations;
#define NVN_HANDLE_TEX(handle) (int)(handle)
static void limits_init(void) { abort(); }
static RcRegistryPosition vk_exec_resource_position(void) {
    return recorder->resource_op ? (RcRegistryPosition){recorder->fence, recorder->resource_op * 2} : (RcRegistryPosition){0};
}
static int at_read(void) { return !rc_registry_position_compare(original_read, vk_exec_resource_position()); }
static VkUsnapResolveResult vk_usnap_resolve_at(uint64_t address, uint64_t size, uint64_t align, RcRegistryPosition read,
                                              void *desc, void *lease) {
    assert(address==0x10000 && size==4096 && align==64 && !desc && !lease &&
           !rc_registry_position_compare(read,original_read) && at_read());
    return VK_USNAP_RESOLVE_SOURCE_ADVANCED;
}
static VkResult vk_replay_metadata_allocate(size_t bytes, int clear, int producer, RcBudgetTicket *ticket, void **out) {
    assert(at_read() && bytes>sizeof(ComputeSamples) && clear && producer==RC_BUDGET_BUFFER && !ticket->token && !*out);
    *out=calloc(1,bytes); assert(*out);
    ticket->token=++allocations;
    return VK_SUCCESS;
}
static void vk_replay_metadata_free(void *ptr,RcBudgetTicket *ticket) {
    assert(ptr && ticket->token); frees++; ticket->token=0; free(ptr);
}
static void vk_texture_lock(void) { assert(!locked++); }
static void vk_texture_unlock(void) { assert(locked--==1); }
static int vk_texture_deferred(void) { return texture_deferred; }
static int vk_texture_deferred_take(void) { int value=texture_deferred; texture_deferred=0; return value; }
static int twin_compare_resource(const GfxShaderRes *r) { assert(r && r->slot==2); return 1; }
static VkTextureSampleStatus graphics_select_sample_locked(int logical, unsigned flags, VkTextureSample *sample,
    VkTextureAliasRead **alias, VkTexImage *shape, void *failure) {
    assert(locked && logical==55 && !flags && alias && !*alias && shape && !failure && at_read());
    selects++;
    if(producer_pending) return VK_TEXTURE_SAMPLE_CANONICAL_REFUSED;
    *sample=(VkTextureSample){&image,0,1,17};
    return VK_TEXTURE_SAMPLE_READY;
}
static VkTextureSampleStatus vk_texture_resolve_sample_locked(int logical,unsigned flags,VkTextureSample *sample) {
    assert(locked && logical==55 && flags==VK_TEXTURE_READ_REQUIRED && sample && producer_pending && at_read());
    return VK_TEXTURE_SAMPLE_CANONICAL_REFUSED;
}
static VkExecGpaSampleScope *vk_exec_gpa_sample_enter(VkExec *ex,RcRegistryPosition attempted) {
    assert(ex==recorder && at_read() && !scope.active && !attempted.scene);
    scope.active=1;return &scope;
}
static void vk_texture_sample_wait_gpa_locked(VkExec *ex,int logical) {
    assert(ex==recorder && locked && logical==55 && producer_pending && at_read() && scope.active && !scope.requested);
    scope.requested=1;texture_deferred=1;requests++;
}
static int vk_exec_gpa_sample_leave(VkExecGpaSampleScope *pending) { assert(pending==&scope);return scope.requested; }
static void vk_exec_gpa_sample_cancel(VkExecGpaSampleScope *pending) { assert(pending==&scope);scope=(VkExecGpaSampleScope){0}; }
static uint64_t token_of(uint64_t handle) { assert(handle==55);return 11; }
static int res_view_type(int t) { return t; }
static int graphics_sample_shape_current(const GraphicsSample *pick) {
    assert(locked && pick->sample.registration==17 && pick->handle==55 && pick->image.image==701);
    return settled!=0;
}
static VkTexturePresentSource *vk_texture_present_retain_image(const VkTexImage *sample,int native) {
    assert(locked && sample==&image && native==701 && held++==0);return &retained;
}
static void graphics_sample_release(GraphicsSample *sample) {
    assert(sample->hold==&retained && !sample->alias && held--==1);
}
static int vk_sync_stopping(void) { return 0; }
static int vk_device_is_lost(void) { return 0; }
static int vk_exec_recording_failed(void) { return recording_failed; }
static void group_drain(VkExec *ex,int why) { assert(ex==recorder && why==PW_OP); Q.drained=Q.out; }
static void rt_log(const char *message,...) { (void)message; abort(); }
static void rt_fatal(const char *message,...) { (void)message; abort(); }
static VkExecGpaSampleScope *prepare_dispatch_uniform_gpa(VkExec *ex,const VkExecDispatch *dispatch,
    RcRegistryPosition input,RcRegistryPosition attempted) {
    assert(ex==recorder && at_read() && !rc_registry_position_compare(dispatch->read_position,input));
    assert(!!attempted.scene==!!settled);
    return NULL; // This UBO's two exact donors are already visible at the original read.
}
static VkSyncProgressResult vk_exec_gpa_sample_settle(VkExecGpaSampleScope *pending,RcRegistryPosition *attempted) {
    assert(pending==&scope && scope.requested && !recorder->resource_op && recorder->resource_next==9 &&
           !attempted->scene && !held && !settled && producer_pending && texture_deferred);
    producer_pending=0;settled++;
    texture_deferred=0;scope=(VkExecGpaSampleScope){0};*attempted=original_read;
    return VK_SYNC_PROGRESS_COMPLETE;
}
'''

MIDDLE = r'''
static VkExecGraphicsResult vk_exec_dispatch_prepare_native_inputs(VkExec *ex,VkExecDispatch *dispatch,
    RcRegistryPosition attempted,VkExecGpaSampleScope **pending) {
    dispatch_preparations++;
    assert(at_read() && !*pending && !!attempted.scene==!!settled);
    return compute_samples_select(ex,dispatch,attempted,pending);
}
'''
CASES = r'''
int main(void) {
    DrawCtx draw={0};
    VkExec ex={.dc=&draw,.fence=1,.resource_next=9};
    recorder=&ex;
    ex.ubo[NVN_STAGE_CS][0]=(p_bind_buf){0x10000,4096};
    ex.tex[NVN_STAGE_CS][2]=55;
    const GfxShaderRes uniform={.slot=3}, sample={.slot=2,.type=2};
    const VkPipeBinding bindings[]={
        {.kind=GFX_RES_UBO,.stage=GFX_STAGE_CS,.type=VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,.res=&uniform},
        {.kind=GFX_RES_TEX,.stage=GFX_STAGE_CS,.type=13,.res=&sample}
    };
    const VkPipeInfo info={.n_bindings=2,.bindings=bindings};
    const GfxShader shader={0};
    VkExecDispatchImages selection={0};
    VkExecDispatch dispatch={.info=&info,.read_position=original_read,.shader=&shader,.selection=&selection};
    RcRegistryPosition attempted={0};
    const op_hdr command={.op=27};
    assert(prepare_dispatch_inputs(&ex,&command,&dispatch,original_read,&attempted)==VK_EXEC_DISPATCH_NATIVE);
    assert(!rc_registry_position_compare(attempted,original_read));
    assert(ex.resource_next==9 && !ex.resource_op && !recording_failed && !texture_deferred);
    assert(requests==1 && settled==1 && selects==2 && dispatch_preparations==2);
    assert(held==1 && allocations==1 && selection.samples->count==1 && selection.samples->entries[0].sample.image==NULL);
    ex.resource_op=10;
    vk_texture_lock();
    assert(compute_samples_current_locked(&ex,selection.samples));
    ex.tex[NVN_STAGE_CS][2]=56;
    assert(!compute_samples_current_locked(&ex,selection.samples));
    vk_texture_unlock();
    compute_samples_release(&selection.samples);
    assert(!selection.samples && !held && frees==1);
    puts("selected compute samples: exact blocked GPA read, one original-position prefix and one replan passed");
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--draw", type=Path, required=True)
    args = parser.parse_args()
    draw = args.draw.read_text(encoding="utf-8")
    replay = (args.runtime / "vk_exec.c").read_text(encoding="utf-8")
    names = ("compute_samples_release", "compute_samples_current_locked", "graphics_sample_wait", "dispatch_needs_sample_cohort",
             "compute_sample_members", "compute_sample_selected", "compute_samples_select")
    source = PREFIX + "\n".join(function(draw, n) for n in names) + MIDDLE
    source += function(replay, "prepare_dispatch_inputs") + CASES
    cc = Path(os.environ["CC"]).resolve()
    env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
    with tempfile.TemporaryDirectory(prefix="compute-sample-prefix-") as directory:
        c = Path(directory) / "check.c"
        exe = c.with_suffix(".exe")
        c.write_text(source, encoding="utf-8")
        command = [str(cc), "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined", "-fsanitize-trap=all",
                   "-I" + str(args.runtime.resolve()), str(c), "-o", str(exe)]
        subprocess.run(command, env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()

