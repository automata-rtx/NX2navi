"""Exercise actual bounded device scalar staging, read order and native-cut ownership."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source', type=Path, default=ROOT/'runtime/vk_exec.c')
args = parser.parse_args()
text = args.source.read_text()
start = text.index('struct VkExecPointerReadback {\n    VkPreparedStaging stage;\n    uint32_t owners;')
end = text.index('VkMemMirrorInputPolicy vk_exec_mirror_input_policy(', start)

FIXTURE = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vk.h"
#include "vk_exec.h"
static VkExec execution, *x_cur=&execution;
static unsigned rw_chunk;
static int recording, coherent, proof_open, stopped, restore_stage, mutate_after_cut;
static unsigned groups, staging_plans, staging_allocs, staging_releases, waits, reads, native_uses, copies, barriers, invalidates;
static VkSyncProgressResult completion;
struct VkMemSpanCapture { unsigned refs; };
static VkMemSpanCapture capture={1};
static VkCtx context;
static RcRegistryPosition position;
static const uint64_t gpu_va=UINT64_C(0x8000004000), sample=UINT64_C(0x1111222233334444);
static uint64_t mapped_value;
static const VkBuffer source_buffer=(VkBuffer)(uintptr_t)101, stage_buffer=(VkBuffer)(uintptr_t)102;
static const VmaAllocation device_allocation=(VmaAllocation)(uintptr_t)11, staging_allocation=(VmaAllocation)(uintptr_t)12;
static struct {void(*done)(void*);void(*cancel)(void*,int);void *arg;} pending;
static const RcInterval range={UINT64_C(0x8000004000),2,{91,16,8}};
enum {PW_OP};
VkCtx *vk_ctx(void){return &context;}
RcRegistry *rc_registry_runtime(void){return (RcRegistry *)(uintptr_t)1;}
static void group_drain(VkExec *ex,int why){assert(ex==x_cur&&why==PW_OP);groups++;}
int vk_sync_stopping(void){return stopped;}
volatile int32_t vk_lost;
int vk_exec_recording_failed(void){return !recording;}
void vk_device_lost_check(VkResult result,const char *reason){assert(result!=VK_SUCCESS&&reason);vk_lost=1;}
RcRegistryPosition vk_exec_resource_position(void){return position;}
int rc_registry_provisional_read_current(RcRegistry *r,RcRegistryPosition read){
    assert(r==rc_registry_runtime());return proof_open&&read.scene==position.scene&&read.ordinal==position.ordinal;
}
RcRegistryResult rc_registry_read_device_buffer_at(RcRegistry *r,const RcInterval *ranges,uint32_t count,RcRegistryPosition read){
    assert(r==rc_registry_runtime()&&count==1&&ranges==&range&&read.scene==position.scene&&read.ordinal==position.ordinal);
    reads++;return proof_open?RC_REGISTRY_OK:RC_REGISTRY_BLOCKED;
}
int vk_mem_span_capture_current(const VkMemSpanCapture *value,const VkMemSpan *span){
    assert(value==&capture&&value->refs&&span->buffer==source_buffer);return coherent;
}
int vk_mem_span_record_input(VkMemSpanCapture *value,const VkMemSpan *span){
    return vk_mem_span_capture_current(value,span);
}
VkMemSpanCapture *vk_mem_span_capture_retain(VkMemSpanCapture *value){assert(value==&capture&&value->refs==1);value->refs++;return value;}
void vk_exec_record_native_input_provider(VkExec *ex,VkMemSpanCapture **value){
    assert(ex==x_cur&&*value==&capture&&capture.refs==2);capture.refs--;*value=NULL;native_uses++;
}
VkResult vk_staging_prepare_plan(VkDeviceSize size,VkPreparedStaging *stage,RcAdmissionVector *peak){
    assert(size==8&&!stage->buffer);stage->size=size;peak->amount[RC_BUDGET_RAM]=65536;staging_plans++; return VK_SUCCESS;
}
VkResult vk_staging_prepare_allocate(VkPreparedStaging *stage,RcBudgetTicket *budget,int required){
    assert(stage->size==8&&required&&!budget&&!stage->buffer);
    staging_allocs++;
    if(restore_stage&&!waits)return VK_NOT_READY;
    stage->buffer=stage_buffer;stage->allocation=staging_allocation;stage->map=(uint8_t *)&mapped_value;return VK_SUCCESS;
}
void vk_staging_prepare_cancel(VkPreparedStaging *stage){
    if(stage->buffer){assert(stage->buffer==stage_buffer);staging_releases++;}
    *stage=(VkPreparedStaging){0};
}
uint64_t vk_staging_prepare_supplier(VkDeviceSize size,uint64_t after){assert(size==8&&!after);return restore_stage>0?11:0;}
int vk_staging_prepare_wait(uint64_t supplier){assert(supplier==11&&!copies);waits++;return 1;}
void vk_exec_pass_end(VkExec *ex){assert(x_cur==ex);ex->in_pass=0;}
void vk_exec_barrier(VkExec *ex){assert(x_cur==ex&&!ex->in_pass);barriers++;}
void vk_completion_add_owned(uint64_t fence,void(*done)(void*),void(*cancel)(void*,int),void *arg){
    assert(fence==x_cur->fence&&!pending.arg&&done&&cancel&&arg);pending.done=done;pending.cancel=cancel;pending.arg=arg;
}
VKAPI_ATTR void VKAPI_CALL vkCmdCopyBuffer(VkCommandBuffer cmd,VkBuffer src,VkBuffer dst,uint32_t count,const VkBufferCopy *copy){
    assert(cmd==x_cur->cb&&src==source_buffer&&dst==stage_buffer&&count==1&&copy->srcOffset==16&&copy->size==8);copies++;
}
VKAPI_ATTR void VKAPI_CALL vkCmdPipelineBarrier2(VkCommandBuffer cmd,const VkDependencyInfo *info){
    assert(cmd==x_cur->cb&&info->bufferMemoryBarrierCount==1&&info->pBufferMemoryBarriers->buffer==stage_buffer);
    assert(info->pBufferMemoryBarriers->dstStageMask==VK_PIPELINE_STAGE_2_HOST_BIT);barriers++;
}
VkSyncProgressResult vk_exec_graphics_pool_progress(VkExec *ex,uint64_t prior){
    assert(ex==x_cur&&!prior&&copies==1&&barriers==2&&ex->recorded==1&&pending.arg);
    if(completion==VK_SYNC_PROGRESS_COMPLETE)mapped_value=sample;
    if(mutate_after_cut)coherent=0;
    return completion;
}
VkResult vmaInvalidateAllocation(VmaAllocator allocator,VmaAllocation allocation,VkDeviceSize start,VkDeviceSize size){
    assert(allocator==context.vma&&allocation==staging_allocation&&!start&&size==8&&mapped_value==sample);invalidates++;return VK_SUCCESS;
}
'''

CASES = r'''
static void reset(void){
    assert(!pending.arg&&capture.refs==1);
    execution=(VkExec){.fence=5,.resource_op=12,.cb=(VkCommandBuffer)(uintptr_t)71,.in_pass=1};
    position=(RcRegistryPosition){5,24};
    recording=coherent=proof_open=1; stopped=vk_lost=restore_stage=mutate_after_cut=0;
    groups=staging_plans=staging_allocs=staging_releases=waits=reads=native_uses=copies=barriers=invalidates=0;
    mapped_value=0;completion=VK_SYNC_PROGRESS_COMPLETE;
}
static VkSyncProgressResult read_pointer(uint64_t *value){
    VkMemSpan span={.buffer=source_buffer,.alloc=device_allocation,.offset=16,.avail=8,.cls=VK_MCLS_DEVICE};
    return vk_exec_read_device_pointer(x_cur,gpu_va,&span,&capture,&range,1,position,value);
}
int main(void){
    uint64_t value=7;
    reset();proof_open=0;
    assert(read_pointer(&value)==VK_SYNC_PROGRESS_UNAVAILABLE&&value==7&&!staging_allocs&&!copies);
    reset();restore_stage=-1;
    assert(read_pointer(&value)==VK_SYNC_PROGRESS_UNAVAILABLE&&value==7&&staging_allocs==1&&!copies&&!pending.arg);
    reset();restore_stage=1;
    assert(read_pointer(&value)==VK_SYNC_PROGRESS_COMPLETE&&value==sample&&staging_allocs==2&&waits==1);
    assert(groups==1&&copies==1&&barriers==2&&staging_releases==1&&native_uses==1&&invalidates==1&&position.ordinal==24);
    pending.done(pending.arg);pending.arg=NULL;assert(staging_releases==1);
    reset();completion=VK_SYNC_PROGRESS_STOPPED_AFTER_CUT;value=3;
    assert(read_pointer(&value)==completion&&value==3&&pending.arg&&copies==1&&!staging_releases&&!invalidates);
    pending.cancel(pending.arg,1);pending.arg=NULL;assert(staging_releases==1);
    reset();mutate_after_cut=1;
    assert(read_pointer(&value)==VK_SYNC_PROGRESS_UNAVAILABLE&&value==3&&invalidates==1&&staging_releases==1);
    pending.done(pending.arg);pending.arg=NULL;
    puts("device storage pointer: required stage admission, exact native copy/fence, remap and safe cancellation passed");
}
'''

cc=Path(os.environ['CC'])
env=dict(os.environ,PATH=str(cc.parent)+os.pathsep+os.environ.get('PATH',''))
with tempfile.TemporaryDirectory(prefix='device-pointer-readback-') as directory:
    source=Path(directory)/'check.c';exe=source.with_suffix('.exe')
    source.write_text(FIXTURE+text[start:end]+CASES)
    include=ROOT/'runtime'
    subprocess.run([str(cc),'-std=c11','-O1','-Wall','-Wextra','-Werror','-fsanitize=undefined','-fsanitize-trap=all',
                   '-I'+str(include),'-I'+str(cc.parent.parent/'include/vma'),str(source),'-o',str(exe)],env=env,check=True)
    subprocess.run([str(exe)],env=env,check=True)
