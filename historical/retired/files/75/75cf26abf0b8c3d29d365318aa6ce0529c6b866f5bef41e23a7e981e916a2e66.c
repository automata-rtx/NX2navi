#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <vulkan/vulkan.h>
typedef struct { uint64_t scene,ordinal; } RcRegistryPosition;
typedef struct { uint64_t backing,offset,size; } RcSourceRange;
typedef struct { uint64_t address,mapping;RcSourceRange range; } RcInterval;
typedef struct { VkBuffer buffer; VkDeviceSize offset,avail; } VkMemSpan;
typedef struct { int ref; } VkMemSpanCapture;
typedef struct { VkCommandBuffer cb; uint64_t fence,recorded; } VkExec;
typedef enum { VK_SYNC_PROGRESS_UNAVAILABLE,VK_SYNC_PROGRESS_STOPPED,VK_SYNC_PROGRESS_COMPLETE,
               VK_SYNC_PROGRESS_STOPPED_AFTER_CUT } VkSyncProgressResult;
#include "copy.h"

static VkExec owner={.cb=(VkCommandBuffer)4,.fence=17},*x_cur=&owner;
static int rw_chunk,stop,available=1,held,moved,safe_phase,cut_stop;
static unsigned copies,barriers,adoptions,progress,records;
#define PW_OP 1
static int vk_sync_stopping(void){return stop;}
static int vk_device_is_lost(void){return 0;}
static int vk_exec_recording_failed(void){return stop;}
static void *rc_registry_runtime(void){return &owner;}
static int rc_registry_provisional_read_current(void *r,RcRegistryPosition p){
    return r==&owner && safe_phase && p.scene==17 && p.ordinal==1376;
}
static int device_pointer_current(const VkMemSpan *s,const VkMemSpanCapture *h,const RcInterval *m,
                                   uint32_t n,RcRegistryPosition p) {
    return s->buffer==(VkBuffer)1&&h->ref&&m&&n==1&&available&&!moved&&p.scene==17&&p.ordinal==1376;
}
static void group_drain(VkExec *ex,int why){assert(ex==&owner&&why==PW_OP);}
static void vk_exec_pass_end(VkExec *ex){assert(ex==&owner);}
static int vk_mem_span_record_input(VkMemSpanCapture *h,const VkMemSpan *s){assert(h->ref&&s->buffer);return 1;}
static VkMemSpanCapture *vk_mem_span_capture_retain(VkMemSpanCapture *h){h->ref++;return h;}
static void vk_exec_record_native_input_provider(VkExec *ex,VkMemSpanCapture **h){
    assert(ex==&owner && *h && (*h)->ref==2);
    (*h)->ref--; *h=0; adoptions++;
}
static void record(uint64_t fence,void *context){assert(fence==17&&context==&owner);records++;held++;}
static void vk_exec_barrier(VkExec *ex){assert(ex==&owner);}
static VkSyncProgressResult vk_exec_graphics_pool_progress(VkExec *ex,uint64_t prior){
    assert(ex==&owner&&!prior&&copies==2&&barriers==2);
    progress++;
    if (cut_stop) return VK_SYNC_PROGRESS_STOPPED_AFTER_CUT;
    moved=2==available;
    return VK_SYNC_PROGRESS_COMPLETE;
}
VKAPI_ATTR void VKAPI_CALL vkCmdCopyBuffer(VkCommandBuffer cb,VkBuffer src,VkBuffer dst,uint32_t n,const VkBufferCopy *regions) {
    assert(cb==owner.cb&&held==1&&records==1&&adoptions==1);
    if (!copies++) {
        assert(src==(VkBuffer)1&&dst==(VkBuffer)2&&n==1&&regions[0].srcOffset==32&&
               regions[0].dstOffset==0&&regions[0].size==0x580020);
    } else {
        assert(src==(VkBuffer)2&&dst==(VkBuffer)3&&n==3);
        assert(regions[0].srcOffset==0x270&&regions[1].srcOffset==0x2c0278&&regions[2].srcOffset==0x2c0270);
        for (uint32_t i=0;i<n;i++) assert(regions[i].dstOffset==i*4&&regions[i].size==4);
    }
}
VKAPI_ATTR void VKAPI_CALL vkCmdPipelineBarrier2(VkCommandBuffer cb,const VkDependencyInfo *dep) {
    assert(cb==owner.cb&&dep->bufferMemoryBarrierCount==1);
    const VkBufferMemoryBarrier2 *b=dep->pBufferMemoryBarriers;
    if (!barriers++) {
        assert(b->buffer==(VkBuffer)2&&b->size==0x580020&&b->dstAccessMask==(VK_ACCESS_2_TRANSFER_READ_BIT|
               VK_ACCESS_2_SHADER_STORAGE_READ_BIT));
    } else assert(b->buffer==(VkBuffer)3&&b->size==12&&b->dstAccessMask==VK_ACCESS_2_HOST_READ_BIT);
}
#include "copy.c"

int main(void) {
    VkMemSpan s={(VkBuffer)1,32,0x580020};
    VkMemSpanCapture hold={1};
    RcInterval i={0x1b6cb0000,7,{9,0,0x580020}};
    struct { VkBufferCopy words[3]; } actual={{{0x270,0,4},{0x2c0278,4,4},{0x2c0270,8,4}}};
    VkExecNativeInputCopy out={(VkBuffer)2,(VkBuffer)3,0x580020,actual.words,3,record,&owner};
    RcRegistryPosition read={17,1376};
    assert(vk_exec_copy_native_input(&owner,&s,&hold,&i,1,read,&out)==VK_SYNC_PROGRESS_UNAVAILABLE);
    assert(!copies&&!held);
    safe_phase=1;available=0;
    assert(vk_exec_copy_native_input(&owner,&s,&hold,&i,1,read,&out)==VK_SYNC_PROGRESS_UNAVAILABLE);
    assert(!copies&&!held);
    available=1;actual.words[0].srcOffset=out.bytes;
    assert(vk_exec_copy_native_input(&owner,&s,&hold,&i,1,read,&out)==VK_SYNC_PROGRESS_UNAVAILABLE);
    actual.words[0].srcOffset=0x270;
    for (int test=0;test<3;test++) {
        cut_stop=test==1;
        available=1+(test==2);
        VkSyncProgressResult expected[]={VK_SYNC_PROGRESS_COMPLETE,VK_SYNC_PROGRESS_STOPPED_AFTER_CUT,
                                        VK_SYNC_PROGRESS_UNAVAILABLE};
        assert(vk_exec_copy_native_input(&owner,&s,&hold,&i,1,read,&out)==expected[test]);
        assert(held==1&&copies==2&&barriers==2&&records==1&&adoptions==1&&progress==1&&hold.ref==1);
        held=moved=0;copies=barriers=adoptions=progress=records=0;
    }
    puts("finite pool index read: selected full GPU snapshot, 12-byte readback, ordered prefix and refusal ownership passed");
}
