"""Exercise production snapshot admission/stop boundaries without a GPU or game.

Extracts the actual submission prefix and fence-wait implementation. The host fixture
controls refusal, concurrent stop, queue flushing and completion independently.
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function(text, start):
    begin = text.index(start)
    brace = text.index('{', begin)
    depth = 1
    end = brace + 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[begin:end]


def main():
    text = (ROOT / 'runtime/vk_sync.c').read_text()
    begin = text.index('static uint64_t submit(const')
    end = text.index('    RP_REPLAY_RESET();', begin)
    prefix = text[begin:end] + '''
    (void)c;
    tail_entered = own != NULL;
    reached_record++;
    plat_mutex_unlock(&sub_lock);
    return 100;
}
'''
    stop = function(text, 'void vk_sync_stop_submissions(void)')
    wait = function(text, 'static int fence_wait_impl(uint64_t value, uint64_t timeout_ns) {')
    c = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "resource_core_budget.h"
typedef int PlatMutex;
typedef int PlatCond;
typedef int VkResult;
typedef int VkCommandBuffer;
typedef int VkCtx;
enum { VK_SUCCESS=0, VK_NOT_READY=1 };
#define RP_SCOPE(...)
#define RP_VALUE(...)
#define RP_CALL(id, expression) (expression)
typedef struct { void (*record)(VkCommandBuffer,void *); void *arg; } OwnCommands;
static PlatMutex sub_lock=1, st_lock=2;
static PlatCond cv_done;
static int locked[3], stopping, lost, stop_on_lock, stop_in_service, stop_on_prepared;
static int refused, preflights, flushes, queue_locked, waits, reached_record, tail_entered;
static int selected, canceled, notifications, complete_on_wait;
static uint64_t issued=7, done=6, reserved=10, now;
static int32_t submission_stopping;
void vk_sync_stop_submissions(void);
static int vk_sync_stopping(void) { return stopping || submission_stopping; }
static int vk_device_is_lost(void) { return lost; }
static void vk_sync_start(void) {}
static VkCtx *vk_ctx(void) { static VkCtx c;return &c; }
static void plat_mutex_lock(PlatMutex *lock) {
    assert(!locked[*lock]);locked[*lock]=1;
    if(*lock==1 && stop_on_lock) {stop_on_lock=0;stopping=1;}
}
static void plat_mutex_unlock(PlatMutex *lock) {assert(locked[*lock]);locked[*lock]=0;}
static void plat_cond_broadcast(PlatCond *cv) {(void)cv;notifications++;}
static void resource_core_budget_progress(void) {}
static void vk_usnap_select(void *capture) {assert(!capture);canceled+=selected;selected=0;}
static VkResult vk_exec_snapshot_preflight(const uint64_t *h,int n,RcAdmissionVector *peak) {
    (void)h;(void)n;assert(locked[1]);preflights++;
    *peak=(RcAdmissionVector){{4}};
    if(refused) {refused--;return VK_NOT_READY;}
    selected=1;
    if(stop_on_prepared)stopping=1;
    return VK_SUCCESS;
}
static void vk_queue_lock(void) {assert(!locked[1]);queue_locked=1;flushes++;}
static void vk_queue_unlock(void) {assert(queue_locked);queue_locked=0;}
void resource_core_budget_service(int required,const RcAdmissionVector *peak,RcBudgetProgress *out) {
    assert(required && peak->amount[0]==4 && !locked[1] && !queue_locked && flushes);
    *out=(RcBudgetProgress){.event=1,.blocked_mask=1};
    if(stop_in_service)vk_sync_stop_submissions();
}
void resource_core_budget_wait_since(uint64_t event,uint32_t ms) {
    assert(!locked[1] && event==1 && ms);waits++;
}
static void rt_fatal(const char *fmt,...) {(void)fmt;abort();}
static void shutdown_present_tail(VkCommandBuffer cb,void *arg) {(void)cb;(void)arg;}
static void hold_release(uint64_t v,int a,int b) {(void)v;(void)a;(void)b;}
static uint64_t kern_now_ns(void) {return ++now;}
static void plat_cond_wait(PlatCond *cv,PlatMutex *lock) {
    (void)cv;assert(locked[*lock] && complete_on_wait);waits++;done=issued;
}
static void plat_cond_wait_ns(PlatCond *cv,PlatMutex *lock,uint64_t ns) {
    assert(ns);plat_cond_wait(cv,lock);
}
'''.replace('static void resource_core_budget_progress', 'void resource_core_budget_progress')
    c += stop + '\n' + prefix + '\n' + wait
    c += r'''
static void reset(void) {
    assert(!locked[1] && !locked[2]);
    stopping=lost=stop_on_lock=stop_in_service=stop_on_prepared=refused=0;
    submission_stopping=0;preflights=flushes=waits=reached_record=tail_entered=0;
    selected=canceled=notifications=complete_on_wait=0;issued=7;done=6;reserved=10;
}
int main(void) {
    reset();refused=1;
    assert(submit(NULL,0,NULL,0)==100 && preflights==2 && flushes==1 && waits==1 && reached_record==1);
    reset();stop_on_lock=1;
    assert(submit(NULL,0,NULL,0)==7 && !preflights && !reached_record);
    reset();refused=1;stop_in_service=1;
    assert(submit(NULL,0,NULL,0)==7 && preflights==1 && notifications && !reached_record);
    reset();stop_on_prepared=1;
    assert(submit(NULL,0,NULL,0)==7 && canceled==1 && !selected && !reached_record);
    reset();stopping=1;
    assert(submit(NULL,0,NULL,1)==100 && tail_entered && !preflights && reached_record==1);
    reset();refused=1;stop_in_service=1;
    assert(submit(NULL,0,NULL,1)==100 && tail_entered && preflights==1 && reached_record==1);
    reset();stop_on_prepared=1;
    assert(submit(NULL,0,NULL,1)==100 && tail_entered && canceled==1 && !selected);
    reset();vk_sync_stop_submissions();
    assert(!fence_wait_impl(9,UINT64_MAX) && done==6 && !waits); // canceled reservation is not completion
    complete_on_wait=1;
    assert(fence_wait_impl(7,UINT64_MAX) && done==7 && waits==1); // actual issued work still waits for GPU
    puts("snapshot submission: unlocked pressure, flush progress, stop races, presentation tail and real completion passed");
}
'''
    cc = Path(os.environ.get('CC', r'C:\msys64\ucrt64\bin\clang.exe'))
    env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get('PATH', ''))
    work = ROOT / 'build' / 'test'
    work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='snapshot-submission-', dir=work) as directory:
        source = Path(directory) / 'check.c'
        executable = Path(directory) / 'check.exe'
        source.write_text(c)
        subprocess.run([str(cc), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=undefined', '-fsanitize-trap=undefined',
                        '-I' + str(ROOT / 'runtime'), str(source), '-o', str(executable)], env=env, check=True)
        subprocess.run([str(executable)], env=env, check=True)


if __name__ == '__main__':
    main()
