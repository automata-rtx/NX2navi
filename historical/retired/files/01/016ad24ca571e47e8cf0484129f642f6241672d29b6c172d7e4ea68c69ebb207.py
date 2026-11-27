"""Exercise the production ordered pool grant, exact restore and native lifetime handoff."""
import os
from pathlib import Path
import subprocess
import tempfile

from bind_recipe_check import function

ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / 'runtime/vk_exec_draw.c').read_text()
EXEC_SOURCE = (ROOT / 'runtime/vk_exec.c').read_text()
CC = Path(os.environ['CC'])

PREFIX = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#define VK_POOL_TEX 4
#define VK_POOL_KINDS 16
#define POOL_SETS 2
#define VK_NULL_HANDLE 0
#define GFX_RES_TEX 0
#define VK_SUCCESS 0
#define VK_NOT_READY 1
#define RWT_REGION_CALL(t, code) (code)
typedef uint64_t VkDescriptorSet, VkDescriptorSetLayout, VkImage, VkImageView;
typedef int VkResult;
typedef struct {uint64_t scene, ordinal;} RcRegistryPosition;
typedef struct {uint64_t fence, tex_pool;} VkExec;
typedef struct {int type; VkImage image;} VkTexImage;
typedef struct {int target;} view_t;
typedef struct {VkTexImage image; view_t view; int has_view;} VkTextureRestoreShape;
typedef struct {const VkTexImage *image;} VkTextureSample;
typedef struct {int unused;} ViewKey;
typedef struct {int logical; uint64_t observed;} VkTextureRestore;
typedef struct {int pool, type;} GfxShaderRes;
typedef struct {GfxShaderRes resources[2]; int count;} GfxShader;
typedef struct {const GfxShader *vs, *fs, *ts;} VkPipeState;
typedef struct {int pool;} VkPipeInfo;
typedef struct VkExecPoolGrant VkExecPoolGrant;
typedef struct {const VkPipeInfo *info; VkExecPoolGrant *grant; uint32_t opcode;} VkExecPoolBindScope;
typedef struct {VkImage installed[VK_POOL_KINDS * VK_POOL_TEX];} TextureImagePublication;
typedef int VkExecGraphicsPass;
typedef int VkExecGpaSampleScope;
typedef enum {VK_EXEC_GRAPHICS_COMPAT,VK_EXEC_GRAPHICS_NOOP,VK_EXEC_GRAPHICS_READY,VK_EXEC_GRAPHICS_NEEDS_ORDERED,
 VK_EXEC_GRAPHICS_STOPPED,VK_EXEC_GRAPHICS_UNAVAILABLE,VK_EXEC_GRAPHICS_INVALIDATED} VkExecGraphicsResult;
typedef enum {VK_EXEC_RESTORE_READY,VK_EXEC_RESTORE_STOPPED,VK_EXEC_RESTORE_STALE,VK_EXEC_RESTORE_FAILED} VkExecRestoreResult;
typedef enum {VK_SYNC_PROGRESS_UNAVAILABLE,VK_SYNC_PROGRESS_COMPLETE,VK_SYNC_PROGRESS_STOPPED,
 VK_SYNC_PROGRESS_STOPPED_AFTER_CUT} VkSyncProgressResult;
enum {VK_TEXTURE_SAMPLE_READY, VK_TEXTURE_SAMPLE_UNAVAILABLE};
static unsigned pool_mt, texture_lock;
static uint64_t publication,scope,readable,done,pool_ready_generation,refused_at;
static RcRegistryPosition position;
static int pass_current, stop_request, ordered_current, mapping_changed, restore_stop, scope_useful, record_failed;
static unsigned captures, cancels, native_restores, native_effects, prefix_cuts, prior_waits, refused_reports, history_reports;
static unsigned native_part, native_part_uses[2];
static int available[VK_POOL_TEX], actual_kinds[VK_POOL_TEX], missing_reason[VK_POOL_TEX];
static VkTexImage resident[VK_POOL_TEX];
static TextureImagePublication installed[POOL_SETS];
static int pool_retry;
static uint32_t pool_defer[VK_POOL_TEX],pool_nw;
static struct { struct {VkImageView view;} img[8]; } Z;
static struct {
 VkDescriptorSet set,sets[POOL_SETS];
 TextureImagePublication *publication[POOL_SETS];
 uint64_t cur_fence,set_fence[POOL_SETS],set_generation[POOL_SETS],set_synced[POOL_SETS],logn,
  registration_pool,registration_scope,registration_publication;
 uint32_t set_prepare_refs[POOL_SETS],set_registration_gone[POOL_SETS],kinds,registration_gone_count;
 uint64_t tok[VK_POOL_TEX];
 VkImage image[VK_POOL_KINDS*VK_POOL_TEX];
 uint8_t registration_gone[VK_POOL_TEX],set_rebuild[POOL_SETS],set_prefix_complete[POOL_SETS],set_registration_missing[POOL_SETS];
 int cur,nsets,sealed,registration_bound,wanted_reconcile,registration_live;
} PL;
static void plat_mutex_lock(unsigned *lock){assert(!*lock);(*lock)++;}
static void plat_mutex_unlock(unsigned *lock){assert(*lock);(*lock)--;}
static void vk_texture_lock(void){assert(!texture_lock);texture_lock++;}
static void vk_texture_unlock(void){assert(texture_lock);texture_lock--;}
static uint64_t vk_texture_registration_scope_token(void){return scope;}
static uint64_t vk_texture_registration_publication(void){return publication;}
static RcRegistryPosition vk_exec_resource_position(void){return position;}
static int rc_registry_position_valid(RcRegistryPosition p){return p.scene&&p.ordinal;}
static int rc_registry_position_compare(RcRegistryPosition a,RcRegistryPosition b){return a.scene!=b.scene||a.ordinal!=b.ordinal;}
static int vk_texture_deferred(void){return 0;}
static int vk_sync_stopping(void){return stop_request;}
static int vk_device_is_lost(void){return 0;}
static int vk_exec_recording_failed(void){return record_failed;}
static uint64_t vk_sync_fence_done(void){return done;}
static int pool_current(void){return ordered_current&&PL.cur_fence==position.scene&&PL.registration_publication==publication;}
static int pool_order_current(void){return ordered_current;}
static void fixed_require(void){}
static VkDescriptorSetLayout vk_pool_set_layout(void){return 1;}
static int vk_exec_graphics_pass_current(VkExec *ex,VkExecGraphicsPass *pass){(void)ex;return pass&&pass_current;}
static void rt_fatal(const char *reason){fputs(reason,stderr);abort();}
static void rt_log(const char *format,...){(void)format;}
static void vk_exec_required_graphics_unavailable(VkExec *ex,unsigned opcode,const char *reason){
 (void)ex;(void)opcode;(void)reason;record_failed=1;
}
static unsigned res_view_type(uint16_t k){return k&255;}
static unsigned dummy_index(unsigned k,int ms){assert(!ms);return k;}
static uint64_t pool_slot_token(int id){return id+21;}
static void pool_member_invalidate(uint32_t id){assert(id<VK_POOL_TEX);}
static void pool_set_image(uint32_t kind,uint32_t id,VkImage image,VkImageView view){
 (void)view;PL.image[kind*VK_POOL_TEX+id]=image;installed[PL.cur].installed[kind*VK_POOL_TEX+id]=image;
}
static int gfx_shader_resources(const GfxShader*s,int k,const GfxShaderRes **r){assert(k==GFX_RES_TEX);*r=s->resources;return s->count;}
static int texture_view_key(const VkTexImage *s,const view_t*v,int hv,uint16_t rtype,int storage,ViewKey *o){
 (void)v;(void)hv;(void)o;assert(!storage);return s->type==rtype;
}
static int vk_texture_sample_restore_plan_locked(int id,VkTextureRestoreShape *shape,VkTextureRestore **out){
 assert(texture_lock&&pool_mt);if(!available[id])return 0;
 *shape=(VkTextureRestoreShape){.image={.type=actual_kinds[id]}};
 if(out){*out=malloc(sizeof **out);**out=(VkTextureRestore){id,readable};captures++;}return 1;
}
static VkTextureRestore *vk_texture_sample_restore_capture_locked(int id){
 VkTextureRestoreShape shape;VkTextureRestore *restore=NULL;
 vk_texture_sample_restore_plan_locked(id,&shape,&restore);return restore;
}
static void vk_texture_restore_cancel(VkTextureRestore *restore){if(restore){cancels++;free(restore);}}
static int vk_texture_sample_restore_current(void *input){
 VkTextureRestore *restore=input;return restore->observed==readable;
}
static int vk_texture_sample_restore_install_locked(VkTextureRestore *restore,VkTextureSample *sample){
 assert(texture_lock&&pool_mt);if(restore->observed!=readable)return VK_TEXTURE_SAMPLE_UNAVAILABLE;
 available[restore->logical]=0;sample->image=&resident[restore->logical];return VK_TEXTURE_SAMPLE_READY;
}
static VkExecRestoreResult vk_exec_prepare_texture_restore(VkExec *ex,VkTextureRestore *restore,
 int(*current)(void *),void *ctx,const VkTexImage **out,VkResult *failure){
 (void)failure;assert(ex->fence==position.scene&&!pool_mt&&!texture_lock);native_restores++;
 assert(current(ctx));
 if (restore_stop) return VK_EXEC_RESTORE_STOPPED;
 if (mapping_changed) readable++;
 if (!current(ctx)) return VK_EXEC_RESTORE_STALE;
 resident[restore->logical]=(VkTexImage){actual_kinds[restore->logical],100+restore->logical};
 *out=&resident[restore->logical];return VK_EXEC_RESTORE_READY;
}
static void vk_texture_pool_ctx(int active){(void)active;assert(texture_lock);}
static void vk_pool_retry_remove(int *r,uint32_t id){(void)r;(void)id;}
static void pool_flush(void){assert(texture_lock&&pool_mt);}
static void vk_texture_publication_use(TextureImagePublication *images){
 assert(pool_mt&&images&&native_part<2);native_effects++;native_part_uses[native_part]++;
}
static VkExecGpaSampleScope wait_scope;
static VkExecGpaSampleScope *vk_exec_gpa_sample_enter(VkExec *ex,RcRegistryPosition attempted){
 (void)ex;(void)attempted;assert(!pool_mt&&!texture_lock);return &wait_scope;
}
static int vk_texture_sample_wait_gpa_locked(VkExec *ex,int id){(void)ex;assert(texture_lock);refused_at=id+1;return scope_useful;}
static int vk_exec_gpa_sample_leave(VkExecGpaSampleScope *p){assert(p==&wait_scope);return scope_useful;}
static void vk_exec_gpa_sample_cancel(VkExecGpaSampleScope *p){assert(p==&wait_scope);}
static void vk_exec_sample_source_refused(VkExec *ex,int id){(void)ex;assert(id<0);refused_reports++;}
static void vk_exec_registration_gone(VkExec *ex,int id){(void)ex;assert(id<0);history_reports++;}
'''

STRUCTS = r'''
typedef struct {
 VkPipeState state; struct {const VkPipeInfo *info;} use; VkExecPoolGrant *pool_grant;
 VkExecGraphicsPass *pass; uint32_t opcode; int compatibility;
} VkExecGraphicsDraw;
static VkExecPoolBindScope pool_binding;
'''

NATIVE = r'''
static int pool_fill(VkExec *ex,uint32_t id,uint32_t kinds,uint64_t token){
 (void)ex;(void)token;assert(!available[id]&&texture_lock&&pool_mt);
 for(uint32_t k=0;k<VK_POOL_KINDS;k++)if((kinds>>k&1)&&resident[id].type==pool_kind_type(k))
  pool_set_image(k,id,resident[id].image,resident[id].image);
 pool_sample_availability(id,0);return 1;
}
static void pool_sync(VkExec *ex){
 assert(pool_mt&&graphics_pool_restore);int n=graphics_pool_restore->target_set;
 assert(n>=0&&n<PL.nsets&&!PL.set_prepare_refs[n]);
 assert(!PL.set_fence[n]||PL.set_fence[n]==ex->fence||PL.set_fence[n]<=done);
 if (PL.cur != n) PL.sealed=PL.registration_bound=0;
 PL.cur=n;PL.set=PL.sets[n];PL.cur_fence=PL.set_fence[n]=ex->fence;PL.set_generation[n]++;
 PL.registration_pool=ex->tex_pool;PL.registration_scope=scope;PL.registration_publication=publication;
 PL.set_synced[n]=PL.logn;PL.set_registration_gone[n]=PL.set_registration_missing[n]=0;
 vk_texture_lock();
 for(uint32_t id=0;id<VK_POOL_TEX;id++) {
  if(missing_reason[id])pool_sample_availability(id,missing_reason[id]);
  else if(!pool_need_restore(id,PL.kinds))pool_sample_availability(id,0);
  if(PL.registration_gone[id]&&!PL.set_registration_gone[n]){
   PL.set_registration_gone[n]=id+1;PL.set_registration_missing[n]=PL.registration_gone[id];
  }
 }
 vk_texture_unlock();
 ordered_current=!PL.set_registration_gone[n];
}
static VkSyncProgressResult vk_exec_graphics_pool_progress(VkExec *ex,uint64_t prior){
 assert(!texture_lock&&!pool_mt);
 if(prior){prior_waits++;done=prior;}
 else {prefix_cuts++;vk_exec_pool_registration_prefix_complete(ex->fence);pass_current=0;}
 return VK_SYNC_PROGRESS_COMPLETE;
}
'''

GROUP = r'''
typedef struct {uint32_t op;} op_hdr;
typedef struct {int appended;} Group;
enum {GRAPHICS_BOUNDARY_REPLAN=1,GRAPHICS_BOUNDARY_ORDERED=2};
static VkExecGraphicsDraw *front_draw;
static int graphics_opcode(uint32_t opcode){return opcode==25;}
static VkExecGraphicsResult graphics_input(VkExec *ex,const op_hdr *op,int ordered,RcRegistryPosition attempted,
    VkExecGpaSampleScope **pending,VkExecGraphicsDraw **draw){
 assert(op->op==25&&!ordered&&!pending&&!*draw);
 *draw=front_draw;
 return graphics_pool_prepare(ex,*draw,ordered,1,attempted,pending);
}
static int graphics_input_finished(VkExec *ex,const op_hdr *op,VkExecGraphicsResult result){
 (void)ex;(void)op;return result==VK_EXEC_GRAPHICS_READY||result==VK_EXEC_GRAPHICS_NOOP;
}
static void vk_exec_graphics_draw_cancel(VkExecGraphicsDraw **draw){
 vk_exec_pool_grant_release(&(*draw)->pool_grant);*draw=NULL;
}
static void resource_group_append(Group *g,VkExec *ex,const op_hdr *op,unsigned count,
    VkExecGraphicsDraw *draw,int noop){
 (void)ex;(void)op;assert(count==1&&draw&&!draw->pool_grant&&!noop);g->appended++;
}
static const op_hdr *exercise_group_front(Group *g,VkExec *ex,const op_hdr *o,
    VkExecGraphicsDraw **boundary,int *ordered_boundary){
 const op_hdr *end=NULL;
 do {
 /* production group-front decision */
 } while (0);
 return end;
}
'''

MAIN = r'''
static const GfxShader vs={{{1,3},{2,0}},2}, fs={{{1,0x103},{0,0}},1};
static const VkPipeInfo pooled={1}, unpooled={0};
static const RcRegistryPosition none={0};
static void reset(VkExec *ex,VkExecGraphicsDraw *draw){
 memset(&PL,0,sizeof PL);memset(installed,0,sizeof installed);memset(resident,0,sizeof resident);
 memset(available,0,sizeof available);memset(missing_reason,0,sizeof missing_reason);
 available[1]=available[2]=1;actual_kinds[1]=3;actual_kinds[2]=4;
 PL.nsets=2;PL.sets[0]=11;PL.sets[1]=22;PL.publication[0]=&installed[0];PL.publication[1]=&installed[1];
 PL.kinds=(1u<<2)|(1u<<3)|(1u<<4);PL.registration_live=VK_POOL_TEX;
 *ex=(VkExec){7,91};*draw=(VkExecGraphicsDraw){.state={.vs=&vs,.fs=&fs},.use={&pooled},.opcode=25};
 pool_binding=(VkExecPoolBindScope){0};position=(RcRegistryPosition){7,8};publication=17;scope=18;readable=19;done=0;
 pass_current=1;stop_request=ordered_current=mapping_changed=restore_stop=scope_useful=record_failed=0;
 captures=cancels=native_restores=native_effects=prefix_cuts=prior_waits=refused_reports=history_reports=0;refused_at=0;
 native_part=0;memset(native_part_uses,0,sizeof native_part_uses);
}
int main(void){
 VkExec ex;
 VkExecGraphicsDraw draw;
 reset(&ex,&draw);
 const op_hdr op={25};Group group={0};int ordered_boundary=0;VkExecGraphicsDraw *boundary=NULL;
 front_draw=&draw;
 assert(exercise_group_front(&group,&ex,&op,&boundary,&ordered_boundary)==&op);
 assert(boundary==&draw&&ordered_boundary==GRAPHICS_BOUNDARY_ORDERED&&!group.appended&&!draw.pool_grant);
 assert(!captures&&!native_restores&&!native_effects);
 draw.use.info=&unpooled;boundary=NULL;ordered_boundary=0;
 assert(!exercise_group_front(&group,&ex,&op,&boundary,&ordered_boundary));
 assert(!boundary&&!ordered_boundary&&group.appended==1);

 reset(&ex,&draw);
 assert((vk_exec_pool_shader_kinds(draw.state.vs)|vk_exec_pool_shader_kinds(draw.state.fs))==((1u<<2)|(1u<<3)));
 assert(graphics_pool_prepare(&ex,&draw,0,1,none,NULL)==VK_EXEC_GRAPHICS_NEEDS_ORDERED);
 assert(!captures&&!native_restores&&!native_effects);
 assert(graphics_pool_prepare(&ex,&draw,1,1,none,NULL)==VK_EXEC_GRAPHICS_READY);
 assert(captures==1&&cancels==1&&native_restores==1&&available[2]);
 assert((draw.pool_grant&&draw.pool_grant->held)&&vk_exec_pool_grant_current(&ex,draw.pool_grant)&&!native_effects);
 int i=draw.pool_grant->index;assert(installed[i].installed[2*VK_POOL_TEX+1]==101);
 assert(graphics_pool_prepare(&ex,&draw,1,1,none,NULL)==VK_EXEC_GRAPHICS_READY&&PL.set_prepare_refs[i]==1);
 vk_exec_pool_registration_prefix_complete(ex.fence);
 assert(PL.set_fence[i]==ex.fence&&PL.set_prefix_complete[i]&&vk_exec_pool_grant_current(&ex,draw.pool_grant));
 VkDescriptorSet set=0;
 assert(!graphics_pool_bind(&ex,&unpooled,&set)&&!native_effects);
 VkExecPoolBindScope old_scope=vk_exec_pool_bind_enter((VkExecPoolBindScope){&pooled,draw.pool_grant,25});
 assert(graphics_pool_bind(&ex,&pooled,&set)&&set==PL.sets[i]);
 assert(native_effects==1&&draw.pool_grant->held&&!PL.set_prefix_complete[i]&&PL.set_fence[i]==ex.fence&&PL.sealed);
 vk_exec_pool_registration_prefix_complete(ex.fence);
 assert(PL.set_fence[i]==ex.fence&&PL.set_prefix_complete[i]);
 native_part=1;
 assert(vk_exec_pool_grant_current(&ex,draw.pool_grant));
 assert(graphics_pool_bind(&ex,&pooled,&set)&&set==PL.sets[i]);
 assert(draw.pool_grant->held&&native_part_uses[0]==1&&native_part_uses[1]==1);
 vk_exec_pool_bind_enter(old_scope);
 vk_exec_pool_grant_release(&draw.pool_grant);
 assert(native_effects==2&&PL.set_fence[i]==ex.fence&&!PL.set_prepare_refs[i]);

 reset(&ex,&draw);
 assert(graphics_pool_prepare(&ex,&draw,1,1,none,NULL)==VK_EXEC_GRAPHICS_READY);i=draw.pool_grant->index;
 old_scope=vk_exec_pool_bind_enter((VkExecPoolBindScope){&pooled,draw.pool_grant,25});
 assert(graphics_pool_bind(&ex,&pooled,&set)&&set==PL.sets[i]);
 vk_exec_pool_bind_enter(old_scope);
 vk_exec_pool_grant_release(&draw.pool_grant);
 assert(native_effects==1&&PL.set_fence[i]==ex.fence&&!PL.set_prepare_refs[i]);
 vk_exec_pool_registration_prefix_complete(ex.fence);
 assert(!PL.set_fence[i]);

 reset(&ex,&draw);
 assert(graphics_pool_prepare(&ex,&draw,1,1,none,NULL)==VK_EXEC_GRAPHICS_READY);i=draw.pool_grant->index;
 publication++;
 assert(!vk_exec_pool_grant_current(&ex,draw.pool_grant));
 vk_exec_pool_registration_prefix_complete(ex.fence);assert(PL.set_fence[i]==ex.fence);
 vk_exec_pool_grant_release(&draw.pool_grant);
 assert(!PL.set_fence[i]&&!PL.set_prepare_refs[i]&&!native_effects&&native_restores==1);

 reset(&ex,&draw);mapping_changed=1;
 assert(graphics_pool_prepare(&ex,&draw,1,1,none,NULL)==VK_EXEC_GRAPHICS_UNAVAILABLE);
 assert(captures==1&&cancels==1&&native_restores==1&&!native_effects&&!(draw.pool_grant&&draw.pool_grant->held));
 reset(&ex,&draw);restore_stop=1;
 assert(graphics_pool_prepare(&ex,&draw,1,1,none,NULL)==VK_EXEC_GRAPHICS_STOPPED);
 assert(captures==1&&cancels==1&&native_restores==1&&!native_effects&&!(draw.pool_grant&&draw.pool_grant->held));

 reset(&ex,&draw);missing_reason[3]=POOL_MISSING_HISTORY;
 assert(graphics_pool_prepare(&ex,&draw,1,1,none,NULL)==VK_EXEC_GRAPHICS_UNAVAILABLE);
 assert(history_reports==1&&captures==1&&cancels==1&&!native_restores&&!native_effects);
 reset(&ex,&draw);missing_reason[3]=POOL_SOURCE_REFUSED;scope_useful=1;
 VkExecGpaSampleScope *pending=NULL;
 assert(graphics_pool_prepare(&ex,&draw,1,1,none,&pending)==VK_EXEC_GRAPHICS_NEEDS_ORDERED);
 assert(pending==&wait_scope&&refused_at==4&&!refused_reports&&captures==cancels&&!native_restores&&!native_effects);
 reset(&ex,&draw);missing_reason[3]=POOL_SOURCE_REFUSED;scope_useful=1;
 assert(graphics_pool_prepare(&ex,&draw,1,0,none,NULL)==VK_EXEC_GRAPHICS_NEEDS_ORDERED);
 assert(refused_at==4&&!refused_reports&&captures==cancels&&!native_restores&&!native_effects);

 reset(&ex,&draw);missing_reason[3]=POOL_SOURCE_REFUSED;
 assert(graphics_pool_prepare(&ex,&draw,1,0,none,NULL)==VK_EXEC_GRAPHICS_UNAVAILABLE);
 assert(refused_at==4&&refused_reports==1&&captures==cancels&&!native_restores&&!native_effects&&
        !prior_waits&&!prefix_cuts&&!draw.pool_grant);


 reset(&ex,&draw);PL.set_fence[1]=6;
 assert(graphics_pool_prepare(&ex,&draw,1,1,none,NULL)==VK_EXEC_GRAPHICS_READY&&prior_waits==1&&!prefix_cuts);
 vk_exec_pool_grant_release(&draw.pool_grant);
 reset(&ex,&draw);VkExecGraphicsPass pass=1;draw.pass=&pass;
 PL.cur_fence=PL.set_fence[0]=PL.set_fence[1]=ex.fence;PL.registration_bound=1;
 assert(vk_exec_pool_prepare_info(&ex,1u<<2,&draw.pool_grant,1,0,none,NULL,&pass)==VK_EXEC_GRAPHICS_UNAVAILABLE);
 assert(!prefix_cuts&&!native_effects);
 assert(graphics_pool_prepare(&ex,&draw,1,1,none,NULL)==VK_EXEC_GRAPHICS_INVALIDATED);
 assert(prefix_cuts==1&&!PL.set_fence[0]&&!PL.set_fence[1]&&!native_restores&&!native_effects);
 draw.pass=NULL;
 assert(graphics_pool_prepare(&ex,&draw,1,1,none,NULL)==VK_EXEC_GRAPHICS_READY&&prefix_cuts==1);
 vk_exec_pool_grant_release(&draw.pool_grant);
 puts("ordered pool grant: group boundary, relevant staged member, exact generation, abort, GPA, prior and covered set lifetime passed");
}
'''

names = (
    'pool_kind_type', 'pool_can_stay', 'pool_next_set', 'pool_release_completed_set',
    'vk_exec_pool_registration_prefix_complete', 'pool_sample_availability', 'pool_need_restore',
    'graphics_pool_identity_locked', 'vk_exec_pool_grant_current', 'graphics_pool_release_locked',
    'vk_exec_pool_grant_release', 'vk_exec_pool_bind_enter', 'graphics_pool_bind', 'vk_exec_pool_shader_kinds',
    'graphics_pool_snapshot', 'graphics_pool_restore_current', 'graphics_pool_restore_member', 'graphics_pool_missing',
    'vk_exec_pool_prepare_info', 'graphics_pool_prepare',
)

def definition(name):
    import re
    declaration = re.search(r'^[a-zA-Z_0-9 ]+ ' + name + r'\([^;{]*\)\s*\{', SOURCE, re.M)
    assert declaration, name
    return function(SOURCE[declaration.start():], name)

draw_pool = SOURCE[SOURCE.index('enum { POOL_MISSING_HISTORY'):SOURCE.index('#define POOL_SETS VK_POOL_SETS')]
text = PREFIX + draw_pool + STRUCTS
text += '\n'.join(definition(name) for name in names[:7])
text += NATIVE
text += '\n'.join(definition(name) for name in names[7:])
group = function(EXEC_SOURCE, 'group_start')
start = group.index('        VkExecGraphicsDraw *draw = NULL;')
cut = group.index('        if (cut)', start)
append = group.index('        resource_group_append(g, ex, o, 1, draw, graphics_noop);', cut)
text += GROUP.replace('/* production group-front decision */', group[start:cut] + group[append:group.index('\n', append)])
text += MAIN

with tempfile.TemporaryDirectory(prefix='ordered-pool-', dir=ROOT / 'build/test') as tmp:
    cfile = Path(tmp) / 'ordered_pool.c'
    cfile.write_text(text)
    exe = cfile.with_suffix('.exe')
    env = dict(os.environ, PATH=str(CC.parent) + os.pathsep + os.environ.get('PATH', ''))
    subprocess.run([str(CC), '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                    '-fsanitize-trap=all', str(cfile), '-o', str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
