"""Verify capture transfer, cancellation and shutdown order at the backend caller boundary."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from bind_recipe_check import function

source = (ROOT / "runtime/vk_backend.c").read_text()
selected = "\n".join(function(source, name) for name in
                     ("replay_enqueue", "replay_capture", "replay_submit", "vk_be_submit", "vk_backend_shutdown"))

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum {RI_SUBMIT, RI_RELEASE, DR_FULL, DR_FINISH, DR_GATE, DR_CAPTURE, RQ_CAP=4};
typedef struct {int alive;} VkUsnapCapture;
typedef struct {int alive;} VkDrawScratchCredit;
typedef struct {VkUsnapCapture *snapshot;VkDrawScratchCredit *scratch;} VkReplayCaptureBundle;
typedef int VkResult;
enum {VK_SUCCESS, VK_NOT_READY, VK_ERROR_INITIALIZATION_FAILED};
typedef struct {unsigned data;} RcAdmissionVector, RcBudgetReadiness;
typedef struct {uint64_t event;} RcBudgetProgress;
typedef struct {RcAdmissionVector peak;RcBudgetReadiness before;int drain_older;} VkReplayCaptureWait;
typedef struct {int alive;} VkTextureRegistrationScope;
typedef struct {uint64_t address;} p_bind_buf;
typedef struct {
    const uint64_t *handles;
    int nhandles;
    const p_bind_buf *inherited;
    size_t ninherited;
} VkUsnapInputs;
typedef struct {p_bind_buf slots[8*18];} VkUsnapBindingState;
static VkUsnapBindingState r_uniforms;
typedef struct {
    int kind, n;
    uint64_t submit_no, value, *h;
    VkReplayCaptureBundle captures;
    VkTextureRegistrationScope *registrations;
} ReplayItem;
static ReplayItem rq[RQ_CAP];
static int rq_head,rq_n,r_started=1,r_submitters,rl,rcv;
static uint64_t dr_calls[8],dr_tcalls[8],next_fence;
static int stopping,lost,abort_before_copy,stop_after_copy,scope_releases,capture_releases;
static int scratch_releases, drain_capture, capture_steps;
static unsigned gate_closed, gate_steps, gate_drains;
static uint64_t observed_inherited;
static int vk_sub_in_frame,nvn_submits_in_frame;
static struct {uint64_t frames;} gfx_counters;
static VkUsnapCapture arena;
static VkDrawScratchCredit scratch;
static VkTextureRegistrationScope registrations;
static int shutdown_hooks,waited,simulated_submitter;
static void plat_mutex_lock(int *m){assert(m==&rl&&!*m);*m=1;}
static void plat_mutex_unlock(int *m){assert(m==&rl&&*m);*m=0;}
static void plat_cond_wait(int *c,int *m){
    assert(c==&rcv&&m==&rl&&*m&&stopping&&r_submitters==simulated_submitter);
    assert(shutdown_hooks==2);waited++;r_submitters=0;
}
static void plat_cond_broadcast(int *c){assert(c==&rcv&&rl);}
static int vk_sync_stopping(void){return stopping;}
static int vk_device_is_lost(void){return lost;}
static void replay_main(void *arg){(void)arg;abort();}
static int plat_thread_spawn(void (*main)(void *),void *p,const char *name,int flags){
    (void)main;(void)p;(void)name;(void)flags;abort();
}
static _Noreturn void rt_fatal(const char *text,...){puts(text);abort();}
static uint64_t perf_begin(void){return 0;}
static int core_away_unlocked(void){abort();}
static void core_back_unlocked(int *away){(void)away;abort();}
static void wait_counted(int why,uint64_t t0){(void)why;(void)t0;abort();}
static uint64_t vk_sync_reserve(void){return ++next_fence;}
static void vk_sync_start(void){assert(!rl&&r_submitters);}
static int gfx_replay_async(void){return 1;}
static uint64_t nvn_submit_count(void){return 33;}
static void vk_dlssg_render_start(uint64_t frame){(void)frame;abort();}
static uint64_t submit_sync(const uint64_t *h,int n){(void)h;(void)n;abort();}
static int vk_exec_gate_wait(const uint64_t *h,int n){
    assert(!rl&&r_submitters&&h&&n==1);
    if(gate_closed){gate_steps=1;gate_closed--;return 0;}
    if(gate_steps)assert(gate_steps==4);
    return 1;
}
static int vk_usnap_project(const uint64_t *handles,int n,VkUsnapBindingState *candidate){
    assert(n==1&&!rl&&r_submitters);
    candidate->slots[0].address=*handles;
    return 1;
}
static int nvn_submission_inline_update_max(const uint64_t *handles,int n,uint64_t *bytes){
    assert(handles&&n==1);*bytes=*handles;return 1;
}
static VkTextureRegistrationScope *vk_texture_registration_scope_begin(void){
    assert(r_submitters&&!registrations.alive);registrations.alive=1;return &registrations;
}
static void vk_texture_registration_scope_end(VkTextureRegistrationScope *scope){
    if(scope){assert(scope==&registrations&&scope->alive);scope->alive=0;scope_releases++;}
}
static VkResult vk_usnap_queue_bundle(const VkUsnapInputs *inputs,uint64_t bytes,
                                    VkReplayCaptureBundle *out,VkReplayCaptureWait *wait){
    assert(!rl&&r_submitters&&inputs->handles&&inputs->nhandles==1&&!arena.alive);
    assert(inputs->ninherited==8*18&&bytes==*inputs->handles&&!out->snapshot&&!out->scratch);
    assert(!gate_closed&&registrations.alive);
    if(drain_capture){drain_capture=0;capture_steps=1;wait->drain_older=1;return VK_NOT_READY;}
    observed_inherited=inputs->inherited[0].address;
    stopping=abort_before_copy||stop_after_copy;
    if(abort_before_copy)return VK_ERROR_INITIALIZATION_FAILED;
    arena.alive=scratch.alive=1;
    *out=(VkReplayCaptureBundle){&arena,&scratch};
    return VK_SUCCESS;
}
static void vk_usnap_queue_bundle_cancel(VkReplayCaptureBundle *captures){
    if(captures->snapshot){assert(captures->snapshot==&arena&&arena.alive);arena.alive=0;capture_releases++;}
    if(captures->scratch){assert(captures->scratch==&scratch&&scratch.alive);scratch.alive=0;scratch_releases++;}
    *captures=(VkReplayCaptureBundle){0};
}
static void vk_queue_lock(void){abort();}
static void vk_queue_unlock(void){abort();}
static void resource_core_budget_service(int required,const RcAdmissionVector *peak,RcBudgetProgress *out){
    (void)required;(void)peak;(void)out;abort();
}
static void resource_core_budget_readiness(int required,RcBudgetReadiness *out){(void)required;(void)out;abort();}
static int resource_core_budget_peak_progress(const RcAdmissionVector *peak,const RcBudgetReadiness *old,
                                              const RcBudgetReadiness *now){(void)peak;(void)old;(void)now;abort();}
static void resource_core_budget_wait_since(uint64_t event,unsigned ms){(void)event;(void)ms;abort();}
static void vk_sync_stop_submissions(void){assert(!shutdown_hooks++);stopping=1;}
static void vk_pipeline_stop_preparation(void){assert(shutdown_hooks++==1);}
static void replay_drain(int why){
    if(why==DR_GATE){assert(gate_steps++==1&&!registrations.alive);gate_drains++;return;}
    if(why==DR_CAPTURE){assert(capture_steps++==1&&!registrations.alive);return;}
    assert(why==DR_FINISH&&shutdown_hooks++==2&&!r_submitters&&!rq_n);
}
static void vk_exec_discard_held(void){assert(shutdown_hooks++==3);}
static void gfx_exit_log(void){assert(shutdown_hooks++==4);}
static void vk_present_drain(void){
    if(capture_steps==2){capture_steps++;return;}
    if(!shutdown_hooks){assert(gate_steps++==2);return;}
    assert(shutdown_hooks++==5);
}
static void vk_sync_finish(void){
    if(capture_steps==3){capture_steps++;gate_closed=1;return;}
    assert(gate_steps++==3);
}
static void vk_sync_shutdown(void){assert(shutdown_hooks++==6);}
static void vk_usnap_shutdown(void){assert(shutdown_hooks++==7&&!arena.alive);}
static void vk_exec_draw_scratch_shutdown(void){assert(shutdown_hooks++==8);}
static void vk_mem_shutdown(void){assert(shutdown_hooks++==9);}
static void vk_shutdown(void){assert(shutdown_hooks++==10);}
''' + selected + r'''
int main(void){
    uint64_t handle=71;
    abort_before_copy=1;
    assert(!vk_be_submit(&handle,1)&&!rq_n&&!next_fence&&!r_submitters);
    assert(scope_releases==1&&!capture_releases&&!registrations.alive);
    abort_before_copy=stopping=0;stop_after_copy=1;
    assert(!vk_be_submit(&handle,1)&&!rq_n&&!next_fence&&!r_submitters);
    assert(scope_releases==2&&capture_releases==1&&scratch_releases==1&&!registrations.alive&&!arena.alive&&!scratch.alive);
    assert(!vk_be_submit(&handle,1)&&scope_releases==2); // Late entry never starts capture.
    assert(!r_uniforms.slots[0].address); // A rejected submission never advances FIFO state.

    stop_after_copy=stopping=0;
    gate_closed=1;
    assert(vk_be_submit(&handle,1)==1&&rq_n==1&&!r_submitters);
    assert(gate_steps==4&&gate_drains==1&&!observed_inherited&&r_uniforms.slots[0].address==handle);
    assert(rq[0].h!=&handle&&rq[0].h[0]==handle&&rq[0].submit_no==33);
    assert(rq[0].captures.snapshot==&arena&&rq[0].captures.scratch==&scratch&&rq[0].registrations==&registrations);
    vk_usnap_queue_bundle_cancel(&rq[0].captures);vk_texture_registration_scope_end(rq[0].registrations);
    free(rq[0].h);rq_n=0; // The replay item owns both captures after admission.
    handle=75;
    drain_capture=1;
    assert(vk_be_submit(&handle,1)==2&&observed_inherited==71&&r_uniforms.slots[0].address==75&&capture_steps==4);
    assert(gate_steps==4&&gate_drains==2&&scope_releases==4);
    vk_usnap_queue_bundle_cancel(&rq[0].captures);vk_texture_registration_scope_end(rq[0].registrations);
    free(rq[0].h);rq_n=0;

    r_submitters=simulated_submitter=1;
    vk_backend_shutdown();
    assert(shutdown_hooks==11&&waited==1);
    shutdown_hooks=0;lost=1;
    vk_backend_shutdown();
    assert(shutdown_hooks==7&&waited==1); // Unproven GPU owners remain on device loss.
    puts("replay capture rejection, transfer, submitter drain and shutdown ordering: ok");
}
'''

cc = Path(os.environ["CC"])
env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
work = ROOT / "build/test"
work.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix="replay-submission-ownership-", dir=work) as directory:
    out = Path(directory)
    src, exe = out / "check.c", out / "check.exe"
    src.write_text(fixture)
    subprocess.run([str(cc), "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    "-fsanitize-trap=all", str(src), "-o", str(exe)], check=True, env=env)
    subprocess.run([str(exe)], check=True, env=env)
