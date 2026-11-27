"""Exercise actual descriptor history, ring selection and indexed publication integration without a GPU."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from bind_recipe_check import function

ROOT = Path(__file__).resolve().parents[1]
CC = Path(os.environ["CC"])
source = (ROOT / "runtime/vk_exec_draw.c").read_text()
fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "replay_work_trace.h"
#define VK_POOL_KINDS 2
#define VK_POOL_TEX 4
#define RT_TRACE_PERF 1
static unsigned rt_trace=RT_TRACE_PERF;
static uint64_t pool_diag_image_changes[VK_POOL_TEX];
#define VK_POOL_SAMP 2
#define POOL_LOG 8
#define POOL_WBATCH 3
#define VK_NULL_HANDLE 0
#define VK_IMAGE_LAYOUT_GENERAL 1
#define VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET 1
#define VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE 1
#define VK_DESCRIPTOR_TYPE_SAMPLER 2
typedef uint64_t VkDescriptorSet;
typedef uint64_t VkImage;
typedef uint64_t VkImageView;
typedef uint64_t VkSampler;
typedef struct {uint64_t fence;} VkExec;
typedef struct {VkSampler sampler;VkImageView imageView;int imageLayout;} VkDescriptorImageInfo;
typedef struct {
 int sType;VkDescriptorSet dstSet;uint32_t dstBinding,dstArrayElement,descriptorCount;int descriptorType;
 const VkDescriptorImageInfo *pImageInfo;
} VkWriteDescriptorSet;
typedef struct {
 int id,alive,pending_native;uint32_t limit;VkImage image[VK_POOL_KINDS*VK_POOL_TEX];
} TextureImagePublication;
static struct {
 int nsets,cur,all,ready,sealed,publication_exhausted,wanted_reconcile,registration_bound;
 uint64_t completed_generation,authority,cur_fence;
 VkDescriptorSet sets[3],set;
 TextureImagePublication *publication[3];
 uint32_t publication_updates,set_registration_gone[3],set_prepare_refs[3];
 uint8_t set_rebuild[3],set_registration_missing[3],set_prefix_complete[3];
 uint64_t set_generation[3];
 uint64_t set_fence[3],set_synced[3],logn,last[VK_POOL_KINDS*VK_POOL_TEX+VK_POOL_SAMP];
 uint32_t log[POOL_LOG];
 VkImage image[VK_POOL_KINDS*VK_POOL_TEX];VkImageView view[VK_POOL_KINDS*VK_POOL_TEX];VkSampler samp[VK_POOL_SAMP];
 uint64_t switches,waits,catchup,written,rewrites,writes;
} PL;
typedef struct {int target_set;} GraphicsPoolRestore;
static GraphicsPoolRestore *graphics_pool_restore;
enum {POOL_SOURCE_REFUSED=2};
static VkWriteDescriptorSet pool_w[POOL_WBATCH];
static VkDescriptorImageInfo pool_ii[POOL_WBATCH];
static uint32_t pool_nw;
static uint64_t pool_ready_generation,pool_ready_authority;
static int pool_mt,locked,created,released,used,shared=1,current_proof=1,native_writes,updates,changes,waits,commits;
static uint64_t completed=100;
static TextureImagePublication objects[32];
static VkImageView native_view[3][VK_POOL_KINDS*VK_POOL_TEX];
static VkSampler native_sampler[3][VK_POOL_SAMP];
static VkDescriptorSet chosen;
static int registration_failures, deferred, prefix_candidate, prefix_requests;
static int vk_texture_deferred(void){return deferred;}
static void vk_exec_registration_gone(VkExec *ex,int slot){assert(ex&&slot==-1&&!locked);registration_failures++;}
static void vk_exec_sample_source_refused(VkExec *ex,int slot){assert(ex&&slot==-1&&!locked);registration_failures+=4;}
static int vk_texture_sample_wait_gpa_locked(VkExec *ex,int slot){
 assert(ex&&slot==0&&!locked);
 if(!prefix_candidate)return 0;
 prefix_requests++;return deferred=1;
}
static void pool_order_publish(void){}
static void vk_texture_lock(void){}
static void vk_texture_unlock(void){}
static void pool_association_clear(void){}
static int vk_exec_shared(void){return shared;}
static void plat_mutex_lock(int *p){assert(p==&pool_mt&&!locked);locked=1;}
static void plat_mutex_unlock(int *p){assert(p==&pool_mt&&locked);locked=0;}
__attribute__((noreturn)) static void rt_fatal(const char *s){fputs(s,stderr);abort();}
static TextureImagePublication *vk_texture_publication_create_indexed(uint32_t limit){
 assert(locked&&limit==VK_POOL_KINDS*VK_POOL_TEX&&created<32);
 TextureImagePublication *p=&objects[created++];p->id=created;p->alive=1;p->limit=limit;return p;
}
static void vk_texture_publication_update(TextureImagePublication *p,uint32_t entry,VkImage image){
 assert(locked&&p&&p->alive&&entry<p->limit);updates++;p->pending_native++;
 changes+=p->image[entry]!=image;p->image[entry]=image;
}
static void vk_texture_publication_commit_updates(TextureImagePublication *p){
 // Every ownership update has a corresponding native descriptor write before this commit.
 // This fails if a full queue flush happens after acquiring the next not-yet-queued image.
 assert(locked&&p&&p->alive&&!p->pending_native);commits++;
}
static void vk_texture_publication_release(TextureImagePublication *p){
 assert(locked);if(p){assert(p->alive&&!p->pending_native);p->alive=0;released++;}
}
static void vk_texture_publication_use(TextureImagePublication *p){
 assert((locked||!shared)&&p&&p->alive);used=p->id;
}
static VkDescriptorSet pool_sync_draw_resolve(VkExec *ex){(void)ex;assert(!locked);return chosen;}
static struct {int device;} ctx;
static typeof(ctx) *vk_ctx(void){return &ctx;}
static void vkUpdateDescriptorSets(int device,uint32_t count,const VkWriteDescriptorSet *w,uint32_t copies,const void *copy){
 (void)device;assert(locked&&!copies&&!copy);
 for(uint32_t i=0;i<count;i++){
  unsigned set=(unsigned)w[i].dstSet-1;assert(set<(unsigned)PL.nsets&&w[i].descriptorCount==1);native_writes++;
  if(w[i].dstBinding<VK_POOL_KINDS){
   TextureImagePublication *p=PL.publication[set];assert(p&&p->alive&&p->pending_native>0);
   p->pending_native--;
   native_view[set][w[i].dstBinding*VK_POOL_TEX+w[i].dstArrayElement]=w[i].pImageInfo->imageView;
  }else native_sampler[set][w[i].dstArrayElement]=w[i].pImageInfo->sampler;
 }
}
static int pool_current(void){return current_proof;}
typedef struct {uint64_t(*fence_done)(void);int(*fence_wait)(uint64_t,uint64_t);} GfxBackend;
static uint64_t fence_done(void){return completed;}
static int fence_wait(uint64_t f,uint64_t timeout){assert(timeout==UINT64_MAX);waits++;completed=f;return 1;}
static const GfxBackend *gfx_backend(void){static const GfxBackend b={fence_done,fence_wait};return &b;}
'''
for name in ("pool_flush", "pool_write_to", "pool_write", "pool_set_image", "pool_entry_to",
             "pool_can_stay", "pool_next_set", "pool_take_set",
             "vk_exec_pool_split", "pool_catch_up", "pool_sync_complete", "pool_sync_draw", "vk_exec_texture_publications_clear"):
    prefix = "void " if name == "vk_exec_texture_publications_clear" else "int " if name == "vk_exec_pool_split" else "static "
    if prefix == "static ":
        prefix += "VkDescriptorSet " if name == "pool_sync_draw" else "int " if name in {
            "pool_can_stay", "pool_next_set", "pool_take_set"} else "void "
    signature = prefix + name + ("(void) {" if name == "vk_exec_texture_publications_clear" else "(")
    selected = function(source[source.index(signature):], name)
    if name == "pool_catch_up":
        selected = selected[:selected.index("    if (PL.switches % 3600")] + "}\n"
    fixture += selected
fixture += r'''
static void assert_set(int set){
 TextureImagePublication *p=PL.publication[set];assert(p&&p->alive);
 for(unsigned e=0;e<VK_POOL_KINDS*VK_POOL_TEX;e++)assert(p->image[e]==PL.image[e]&&native_view[set][e]==PL.view[e]);
 for(unsigned s=0;s<VK_POOL_SAMP;s++)assert(native_sampler[set][s]==PL.samp[s]);
}
int main(void){
 PL.nsets=3;PL.cur=0;PL.set=1;PL.cur_fence=1;PL.authority=7;
 for(int i=0;i<3;i++)PL.sets[i]=i+1;
 plat_mutex_lock(&pool_mt);
 // Initial all-set writes have no log history; each native set still acquires its exact owner.
 PL.all=1;
 for(unsigned k=0;k<VK_POOL_KINDS;k++)for(unsigned i=0;i<VK_POOL_TEX;i++)pool_set_image(k,i,100+k*10+i,1000+k*10+i);
 for(unsigned s=0;s<VK_POOL_SAMP;s++){PL.samp[s]=700+s;pool_write(VK_POOL_KINDS,s,0,PL.samp[s]);}
 PL.all=0;pool_flush();assert(created==3&&PL.logn==0&&!PL.publication_updates);
 for(int i=0;i<3;i++)assert_set(i);
 TextureImagePublication *owner=PL.publication[0];int before=updates,changed=changes,native=native_writes;
 pool_sync_complete();pool_sync_complete();assert(created==3&&!released&&PL.publication[0]==owner&&updates==before);
 uint64_t identity_serial=pool_diag_image_changes[0];
 pool_set_image(0,0,PL.image[0],PL.view[0]);assert(!pool_nw&&updates==before&&native_writes==native);
 assert(pool_diag_image_changes[0]==identity_serial);
 // A view-only change writes Vulkan but retains the same exact image hold and owner.
 pool_set_image(0,0,PL.image[0],9000);pool_flush();
 assert(pool_diag_image_changes[0]==identity_serial+1);
 assert(changes==changed&&created==3&&!released&&PL.publication[0]==owner&&native_view[0][0]==9000);
 assert(native_view[1][0]==1000&&PL.publication[1]->image[0]==100);
 // Same raw view, different physical image must enter the history and update ownership.
 uint64_t cursor=PL.logn;pool_set_image(0,0,501,9000);pool_flush();
 assert(pool_diag_image_changes[0]==identity_serial+2);
 assert(PL.logn==cursor+1&&changes==changed+1&&owner->image[0]==501&&native_view[0][0]==9000);
 // Repeated writes to one slot deduplicate at catch-up; the target receives the final association.
 pool_set_image(0,0,502,9001);pool_set_image(0,0,503,9002);pool_flush();
 PL.cur=1;PL.set=2;before=updates;pool_catch_up(0,PL.logn);
 assert(updates==before+1&&PL.publication[1]->image[0]==503);assert_set(1);
 // Lost history rebuilds descriptors AND exact ownership, including both image kinds and samplers.
 PL.cur=0;PL.set=1;
 for(unsigned n=0;n<POOL_LOG+3;n++)pool_set_image(n%2,n%VK_POOL_TEX,800+n,1800+n);
 pool_flush();PL.samp[1]=999;pool_write(VK_POOL_KINDS,1,0,999);pool_flush();
 PL.cur=2;PL.set=3;before=updates;pool_catch_up(0,PL.logn);
 assert(PL.rewrites==1&&updates==before+VK_POOL_KINDS*VK_POOL_TEX);assert_set(2);
 // Explicit rebuild repairs a reclaimed set even with an unchanged log cursor.
 vk_texture_publication_release(PL.publication[2]);PL.publication[2]=NULL;PL.set_rebuild[2]=1;
 memset(native_view[2],0,sizeof native_view[2]);pool_catch_up(PL.logn,PL.logn);
 assert(!PL.set_rebuild[2]&&created==4&&released==1);assert_set(2);
 // Sealed/current reuse is read-only; stale proof rotates and waits before any set update.
 VkExec ex={.fence=20};PL.cur=0;PL.set=1;PL.cur_fence=20;PL.set_fence[1]=10;completed=9;
 assert(vk_exec_pool_split(20)&&PL.sealed);uint64_t from=999;before=updates;
 assert(!pool_take_set(&ex,&from)&&PL.cur==0&&PL.sealed&&updates==before&&!waits);
 current_proof=0;assert(pool_take_set(&ex,&from)&&PL.cur==1&&!PL.sealed&&waits==1);
 pool_catch_up(from,PL.logn);assert_set(1);pool_sync_complete();
 plat_mutex_unlock(&pool_mt);
 // Binding the older ring set uses that set's owner, never PL.cur's owner.
 chosen=1;assert(pool_sync_draw(&ex)==1&&used==PL.publication[0]->id&&!locked);
 deferred=1;
 chosen=3;assert(!pool_sync_draw(&ex)&&used==PL.publication[0]->id&&!registration_failures);
 deferred=0;
 PL.set_registration_gone[2]=1;
 chosen=3;assert(!pool_sync_draw(&ex)&&used==PL.publication[0]->id&&registration_failures==1&&!locked);
 PL.set_registration_missing[2]=POOL_SOURCE_REFUSED;
 assert(!pool_sync_draw(&ex)&&registration_failures==5&&!locked);
 prefix_candidate=1;
 assert(!pool_sync_draw(&ex)&&registration_failures==5&&prefix_requests==1&&deferred&&!locked);
 assert(used==PL.publication[0]->id); // Pending writes no descriptor-set use into this scene.
 deferred=0;
 PL.set_registration_gone[2]=0;
 chosen=3;assert(pool_sync_draw(&ex)==3&&used==PL.publication[2]->id&&!locked);
 vk_exec_texture_publications_clear();assert(released==created&&!pool_ready_generation&&!pool_ready_authority&&!locked);
 for(int i=0;i<3;i++)assert(!PL.publication[i]);
 // A missing owner on a genuinely empty set is created once; completion needs no full scan.
 plat_mutex_lock(&pool_mt);PL.cur=0;pool_sync_complete();before=updates;pool_sync_complete();
 assert(updates==before&&created==5);plat_mutex_unlock(&pool_mt);vk_exec_texture_publications_clear();assert(released==created&&commits>0);
 puts("pool publication: initial all-set ownership, stable view-only updates, image identity changes, history loss, flush commits, sealed rotation and teardown passed");
}
'''
env = dict(os.environ, PATH=str(CC.parent) + os.pathsep + os.environ.get("PATH", ""))
with tempfile.TemporaryDirectory(prefix="pool-publication-", dir=ROOT / "build/test") as tmp:
    path = Path(tmp) / "publication.c"
    path.write_text(fixture)
    exe = path.with_suffix(".exe")
    subprocess.run([str(CC), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-fsanitize-trap=all", "-I", str(ROOT / "runtime"),
                    str(path), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)

