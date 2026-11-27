#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <vulkan/vulkan.h>
typedef struct { uint64_t scene,ordinal; } RcRegistryPosition;
typedef struct { uint64_t backing,offset,size; } RcSourceRange;
typedef struct { uint64_t address,mapping;RcSourceRange range; } RcInterval;
typedef struct { VkBuffer buffer; VkDeviceSize offset,avail; } VkMemSpan;
typedef struct { int ref,valid; } VkMemSpanCapture;
typedef struct { VkCommandBuffer cb; uint64_t fence,recorded; } VkExec;
typedef enum { VK_SYNC_PROGRESS_UNAVAILABLE,VK_SYNC_PROGRESS_COMPLETE,VK_SYNC_PROGRESS_STOPPED,
               VK_SYNC_PROGRESS_STOPPED_AFTER_CUT } VkSyncProgressResult;
#include "../private-pool-index-input/batch-copy.h"
#define PW_OP 1

static VkExec execution={.cb=(VkCommandBuffer)1,.fence=42},*x_cur=&execution;
static int rw_chunk,stop,cut_stop,remap;
static unsigned copies,barriers,adoptions,provider_syncs,prefix,owner_record,held;
static VkMemSpanCapture a={1,1}, b={1,1};
static int vk_sync_stopping(void){return stop;}
static int vk_device_is_lost(void){return 0;}
static int vk_exec_recording_failed(void){return stop;}
static void *rc_registry_runtime(void){return &execution;}
static int rc_registry_provisional_read_current(void *r,RcRegistryPosition p){return r==&execution&&p.scene==42&&p.ordinal==6326;}
static int pool_native_read_current(const VkMemSpan *s,const VkMemSpanCapture *c,const RcInterval *m,
    uint32_t n,RcRegistryPosition p) {
    return s->buffer&&c->ref&&c->valid&&m&&n==1&&p.scene==42&&p.ordinal==6326;
}
static void group_drain(VkExec *ex,int why){assert(ex==&execution&&why==PW_OP);}
static void vk_exec_pass_end(VkExec *ex){assert(ex==&execution);}
static int vk_mem_span_record_input(VkMemSpanCapture *h,const VkMemSpan *s){assert(h->ref&&s->buffer);provider_syncs++;return 1;}
static VkMemSpanCapture *vk_mem_span_capture_retain(VkMemSpanCapture *h){h->ref++;return h;}
static void vk_exec_record_native_input_provider(VkExec *ex,VkMemSpanCapture **h){
    assert(ex==&execution&&*h&&(*h)->ref==2);
    (*h)->ref--;*h=NULL;adoptions++;
}
static void record(uint64_t fence,void *context){
    assert(fence==42&&context==&execution&&adoptions==2&&provider_syncs==2&&!copies);
    owner_record++;
    held=2;
}
static void vk_exec_barrier(VkExec *ex){assert(ex==&execution&&held==2);}
static VkSyncProgressResult vk_exec_graphics_pool_progress(VkExec *ex,uint64_t prior){
    assert(ex==&execution&&!prior&&copies==3&&barriers==2);
    prefix++;
    if(remap)b.valid=0;
    return cut_stop?VK_SYNC_PROGRESS_STOPPED_AFTER_CUT:VK_SYNC_PROGRESS_COMPLETE;
}
VKAPI_ATTR void VKAPI_CALL vkCmdCopyBuffer(VkCommandBuffer cb,VkBuffer src,VkBuffer dst,uint32_t n,const VkBufferCopy *r) {
    assert(cb==execution.cb&&held==2);
    switch(copies++){
    case 0: assert(src==(VkBuffer)1&&dst==(VkBuffer)3&&n==1&&r[0].srcOffset==32&&r[0].size==0x580020);break;
    case 1: assert(src==(VkBuffer)3&&dst==(VkBuffer)5&&n==2&&r[0].srcOffset==0x2c0270&&
                   r[0].dstOffset==0&&r[1].dstOffset==4&&r[1].srcOffset==0x2c0278&&r[1].size==4);break;
    case 2: assert(src==(VkBuffer)2&&dst==(VkBuffer)5&&n==2&&r[0].srcOffset==16&&r[0].dstOffset==8&&
                   r[1].srcOffset==20&&r[1].dstOffset==12&&r[1].size==4);break;
    default: assert(0);
    }
}
VKAPI_ATTR void VKAPI_CALL vkCmdPipelineBarrier2(VkCommandBuffer cb,const VkDependencyInfo *d) {
    assert(cb==execution.cb);
    if (!barriers++){
        assert(d->bufferMemoryBarrierCount==1&&copies==1);
        for (uint32_t i=0;i<1;i++)
            assert(d->pBufferMemoryBarriers[i].buffer==(VkBuffer)(uintptr_t)(3+i)&&
                   d->pBufferMemoryBarriers[i].dstAccessMask==
                     (VK_ACCESS_2_TRANSFER_READ_BIT|VK_ACCESS_2_SHADER_STORAGE_READ_BIT));
    } else assert(d->bufferMemoryBarrierCount==1&&copies==3&&d->pBufferMemoryBarriers[0].buffer==(VkBuffer)5&&
                  d->pBufferMemoryBarriers[0].size==16&&d->pBufferMemoryBarriers[0].dstAccessMask==VK_ACCESS_2_HOST_READ_BIT);
}
#include "copy-with-scalars.c"

int main(void) {
    VkMemSpan first={(VkBuffer)1,32,0x580020}, second={(VkBuffer)2,16,0x2000};
    RcInterval m[]={{0x10000,1,{8,0,0x580020}},{0x90000,2,{10,0,0x2000}}};
    VkBufferCopy ab[]={{0x2c0270,0,4},{0x2c0278,4,4}}, cd[]={{0,8,4},{4,12,4}};
    VkExecNativeInputCopy plan[]={{&first,&a,m,1,(VkBuffer)3,first.avail,ab,2},
                                 {&second,&b,m+1,1,VK_NULL_HANDLE,8,cd,2}};
    b.valid=0;
    assert(vk_exec_copy_native_inputs(&execution,(RcRegistryPosition){42,6326},plan,2,(VkBuffer)5,record,&execution)==VK_SYNC_PROGRESS_UNAVAILABLE);
    assert(!copies&&!provider_syncs&&!held);
    b.valid=1;cd[0].dstOffset=4;
    assert(vk_exec_copy_native_inputs(&execution,(RcRegistryPosition){42,6326},plan,2,(VkBuffer)5,record,&execution)==VK_SYNC_PROGRESS_UNAVAILABLE);
    assert(!copies&&!provider_syncs&&!held);
    cd[0].dstOffset=8;
    for (unsigned test=0;test<3;test++){
        cut_stop=test==1;
        remap=test==2;
        VkSyncProgressResult expected[]={VK_SYNC_PROGRESS_COMPLETE,VK_SYNC_PROGRESS_STOPPED_AFTER_CUT,
                                         VK_SYNC_PROGRESS_UNAVAILABLE};
        assert(vk_exec_copy_native_inputs(&execution,(RcRegistryPosition){42,6326},plan,2,(VkBuffer)5,record,&execution)==expected[test]);
        assert(copies==3&&barriers==2&&prefix==1&&held==2&&a.ref==1&&b.ref==1&&owner_record==1);
        copies=barriers=prefix=held=owner_record=provider_syncs=adoptions=0;
        b.valid=1;
    }
    puts("finite ordered input: one immutable descriptor plus one scalar-only pointer, shared 16-byte readback and prefix, retained stop/remap outcomes");
}
