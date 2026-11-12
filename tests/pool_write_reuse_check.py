"""Exercise production texture-pool writes against a descriptor-table oracle, including handle reuse."""
from pathlib import Path
import subprocess,sys
root=Path(__file__).resolve().parents[1]
s=(root/'runtime/vk_exec_draw.c').read_text()
production=s[s.index('static void pool_flush(void)'):s.index('// An entry whose wanted value PL.view')]
set_view=s[s.index('static void pool_set_view('):s.index('// Writes entry e (binding')]
harness=r'''
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <assert.h>
#include <string.h>
#define VK_POOL_KINDS 2
#define VK_POOL_TEX 16
#define VK_POOL_SAMP 4
#define POOL_WBATCH 512
#define ENTRIES (VK_POOL_KINDS*VK_POOL_TEX+VK_POOL_SAMP)
static struct { VkDescriptorSet sets[4]; int nsets,cur,write_reuse; uint64_t *value_tag,*set_tag,writes,avoided; VkImageView view[ENTRIES]; } PL;
static VkWriteDescriptorSet pool_w[POOL_WBATCH];
static VkDescriptorImageInfo pool_ii[POOL_WBATCH];
static uint32_t pool_nw;
static struct { VkDevice device; } ctx;
#define vk_ctx() (&ctx)
#define rt_fatal(...) abort()
static uint64_t actual[4][ENTRIES],expected[4][ENTRIES],life[1024];
static int calls;
VKAPI_ATTR void VKAPI_CALL vkUpdateDescriptorSets(VkDevice d,uint32_t n,const VkWriteDescriptorSet *w,uint32_t nc,const VkCopyDescriptorSet *c) {
    calls++;
    for(uint32_t i=0;i<n;i++) {
        int set=(int)(uintptr_t)w[i].dstSet-1;
        int e=w[i].dstBinding*VK_POOL_TEX+w[i].dstArrayElement;
        assert(w[i].descriptorCount==1 && set>=0 && set<4 && e<ENTRIES);
        const VkDescriptorImageInfo *v=w[i].pImageInfo;
        assert(v->imageLayout==VK_IMAGE_LAYOUT_GENERAL);
        actual[set][e]=v->imageView ? life[(uintptr_t)v->imageView] : (uintptr_t)v->sampler;
    }
}
'''+production+r'''
static int desired_updates;
static void pool_write(uint32_t binding, uint32_t id, VkImageView view, VkSampler samp) {
    desired_updates++;
    pool_write_to(PL.sets[PL.cur], binding, id, view, samp);
}
'''+set_view+r'''
static void write_one(int set,int binding,int id,int handle,uint64_t tag) {
    PL.value_tag[binding*VK_POOL_TEX+id]=tag;
    expected[set][binding*VK_POOL_TEX+id]=binding<VK_POOL_KINDS ? life[handle] : handle;
    pool_write_to(PL.sets[set],binding,id,binding<VK_POOL_KINDS ? (VkImageView)(uintptr_t)handle : VK_NULL_HANDLE,
                  binding==VK_POOL_KINDS ? (VkSampler)(uintptr_t)handle : VK_NULL_HANDLE);
}
static void check(void) { pool_flush();assert(!memcmp(actual,expected,sizeof actual)); }
int main(void) {
    PL.nsets=4;PL.cur=1;PL.write_reuse=1;
    PL.value_tag=calloc(ENTRIES,sizeof(uint64_t));PL.set_tag=calloc(4*ENTRIES,sizeof(uint64_t));
    for(int i=0;i<4;i++)PL.sets[i]=(VkDescriptorSet)(uintptr_t)(i+1);
    life[100]=65;life[101]=66;
    write_one(0,0,0,100,65);check();uint64_t n=PL.writes;
    write_one(0,0,0,100,65);check();assert(PL.writes==n && PL.avoided==1);
    write_one(1,0,0,100,65);check();assert(PL.writes==n+1); // another rotating set still needs its own write
    write_one(0,0,0,101,66);check();write_one(0,0,0,100,65);check(); // A -> B -> A really updates
    life[100]=67;write_one(0,0,0,100,67);check(); // recycled numeric handle is a different view
    write_one(2,0,0,100,0);check();n=PL.writes;write_one(2,0,0,100,0);check();assert(PL.writes==n+1); // unknown identity never skipped
    for(int i=0;i<4000;i++) {
        int set=i%4,b=(i/4)%3,id=(i/12)%(b==2?4:16),h=100+(i%2);
        write_one(set,b,id,h,b==2?h:life[h]);
        if(i%251==0)check();
    }
    check();assert(calls>1 && PL.avoided>1);
    PL.write_reuse=0;n=PL.writes;int before=calls;
    for(int i=0;i<600;i++)write_one(0,0,0,100,67);
    check();assert(PL.writes==n+600 && calls==before+2); // automatic full batch and trailing batch
    PL.write_reuse=1;PL.cur=0;
    expected[0][1]=life[100];
    pool_set_view(0,1,(VkImageView)(uintptr_t)100,67);check();assert(desired_updates==1);
    pool_set_view(0,1,(VkImageView)(uintptr_t)100,67);check();assert(desired_updates==1);
    life[100]=68;expected[0][1]=68;
    pool_set_view(0,1,(VkImageView)(uintptr_t)100,68);check();assert(desired_updates==2);
    pool_set_view(0,1,(VkImageView)(uintptr_t)100,0);check();assert(desired_updates==3);
    pool_set_view(0,1,(VkImageView)(uintptr_t)100,0);check();assert(desired_updates==4);
    free(PL.value_tag);free(PL.set_tag);
    puts("pool descriptor reuse: table oracle, rotation, handle reincarnation, unknown identities, batching and override passed");
}
'''
out=root/'build/test/pool_write_reuse';out.mkdir(parents=True,exist_ok=True)
c=out/'check.c';c.write_text(harness);exe=out/'check.exe'
clang=sys.argv[1] if len(sys.argv)>1 else 'C:/msys64/ucrt64/bin/clang.exe'
subprocess.run([clang,'-std=gnu11','-O2',str(c),'-o',str(exe)],check=True)
subprocess.run([str(exe)],check=True)
