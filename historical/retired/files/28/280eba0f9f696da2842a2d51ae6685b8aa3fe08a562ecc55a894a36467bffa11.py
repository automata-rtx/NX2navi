"""Exercise actual ordered command ownership, sharing, cancellation and completion without Vulkan."""
from pathlib import Path
import os, subprocess, tempfile
ROOT=Path('E:\\OOT Remake Recomp Project\\.worktrees\\resource-path\\build\\resource-core-hybrid-12d\\baseline-60e58dbb')
CC=Path(os.environ['CC'])
source=Path('E:\\OOT Remake Recomp Project\\.worktrees\\resource-path\\build\\resource-core-hybrid-canonical-frontier\\lane\\runtime\\resource_command_effects.c').read_text()
source='\n'.join(line for line in source.splitlines() if not line.startswith('#include'))
image=(ROOT/'runtime/resource_image_write.c').read_text()
image='\n'.join(line for line in image.splitlines() if not line.startswith('#include'))
prefix=r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "resource_command_effects.h"
#include "resource_image_write.h"
static RcRegistry *registry;
#define rc_registry_runtime() registry
typedef int PlatMutex;
#define PLAT_MUTEX_INIT 0
static void plat_mutex_lock(PlatMutex *p){assert(!*p);*p=1;}
static void plat_mutex_unlock(PlatMutex *p){assert(*p);*p=0;}
static void rt_log(const char *s,...){(void)s;}
static void rt_fatal(const char *s){fputs(s,stderr);abort();}
static int nvn_gpu_only(uint64_t a){return a>=UINT64_C(0xf000000000000000);}
static struct {uint64_t fence;void(*done)(void*);void(*cancel)(void*,int);void *arg;} q[16];
static unsigned nq;
static void vk_completion_add_owned(uint64_t f,void(*done)(void*),void(*cancel)(void*,int),void *arg){
 assert(nq<16);q[nq++]=(typeof(q[0])){f,done,cancel,arg};
}
'''
draw=(ROOT/'runtime/vk_exec_draw.c').read_text()
start=draw.index('    uint32_t write_class=gfx_shader_guest_writes(shader);')
end=draw.index('    if(write_class || queried_img)',start)
fallback=draw[draw.index('compatibility:\n',end):draw.index('\n}',draw.index('compatibility:\n',end))]
semantic=r'''
#include "resource_core_effects.h"
typedef struct {unsigned flags,cbuf_slot;} GfxShaderRes;
typedef struct {uint32_t classification;GfxShaderRes reflection;} GfxShader;
typedef struct {ResourceCommandEffects *commands;unsigned image_count;const GfxShader *shader[8];int gpa_unknown;} EffectDeclaration;
#define GFX_RES_IMG 0
#define GFX_RES_SSBO 1
#define VK_GPA_CB_SLOT 0x40
static struct {unsigned readonly_stages,opaque_stages;} effect_stats;
static uint32_t gfx_shader_guest_writes(const GfxShader *s){return s->classification;}
static int gfx_shader_write_inventory_complete(const GfxShader *s){return !s->classification;}
static void semantic_stage(EffectDeclaration *d,const GfxShader *shader){
 unsigned first_image=0;int st=0;
'''+draw[start:end]+'''if(!write_class){effect_stats.readonly_stages++;return;}
'''+fallback+"}\n"

tests=r'''
static RcRegistryHandle source(uint64_t a){RcRegistryHandle h;assert(rc_registry_source(registry,a,(RcSourceRange){1,a,8},&h)==RC_REGISTRY_OK);return h;}
static int visible(RcRegistryHandle h){RcRegistryObservation o;return rc_registry_observe(registry,h,1,&o)==RC_REGISTRY_OK;}
static ResourceCommandEffects *command(uint64_t scene,uint64_t ordinal){
 assert(rc_registry_declare_through(registry,(RcRegistryPosition){scene,ordinal-1})==RC_REGISTRY_OK);
 return resource_effects_create((RcRegistryPosition){scene,ordinal});
}
static void seal(uint64_t scene,uint64_t ordinal){assert(rc_registry_declare_through(registry,(RcRegistryPosition){scene,ordinal})==RC_REGISTRY_OK);}
static void handoff(uint64_t scene,uint64_t ordinal){assert(rc_registry_handoff_through(registry,(RcRegistryPosition){scene,ordinal})==RC_REGISTRY_OK);}

static int opaque_test_unhanded(const void *p) {return *(const int *)p==0;}
static int opaque_test_handed(const void *p) {
 return *(const int *)p == 2 ? RC_EFFECT_PART_COMPLETED : *(const int *)p ? RC_EFFECT_PART_HANDED : RC_EFFECT_PART_OPEN;
}
static void opaque_test_drop(void *p,void *owner,int unknown) {
 (void)unknown;assert(p==owner);
}
static void opaque_test_declare(uint64_t scene,int stamped,int *part) {
 ResourceCommandEffects *effects=command(scene,3);
 RcRegistryWrite guard;
 assert(resource_effects_opaque_intervals(effects,&guard)==RC_REGISTRY_OK);
 seal(scene,3);
 ResourceCommandEffects *previous=resource_effects_enter(effects);
 resource_effects_emitted();
 resource_effects_retain_part_disposition(part,opaque_test_unhanded,opaque_test_handed,part,opaque_test_drop);
 if(stamped)resource_effects_record_opaque_part((RcRegistryNativeRecording){10+scene,0x99000+scene});
 resource_effects_leave(previous);
 handoff(scene,3);
 resource_effects_release(effects);
}
static void completed_opaque_seed_frontier(void) {
 enum {EARLIER_MERGED, LATE_SETTLEMENT, UNRESOLVED, UNSTAMPED, CANCELED, WRONG_SEED, NOT_FULL};
 const RcInterval plane={0xf002000003f48e00ull,9,{8,0x3f48e00,128}};
 const RcRegistryPosition seed_at={3,5}, read_at={4,2};
 const RcRegistryNativeRecording recording={29,0x99900};
 for(int variant=EARLIER_MERGED;variant<=NOT_FULL;variant++) {
  registry=rc_registry_create((RcRegistryConfig){16,32,4});assert(registry);
  int first=2, second=variant==CANCELED?0:variant==UNRESOLVED?1:2;
  opaque_test_declare(1,1,&first);
  assert(nq==1);
  q[0].done(q[0].arg);nq=0;
  const uint64_t earlier=rc_registry_completed_native_guard_before(registry);
  assert(earlier && !rc_registry_unresolved_guard(registry).id);
  opaque_test_declare(2,variant!=UNSTAMPED,&second);
  assert(nq==1);
  if(variant!=LATE_SETTLEMENT) {
   if(variant==CANCELED || variant==UNRESOLVED)q[0].cancel(q[0].arg,variant==UNRESOLVED);
   else q[0].done(q[0].arg);
   nq=0;
  }
  const uint64_t captured=rc_registry_completed_native_guard_before(registry);
  assert((captured>earlier)==(variant==EARLIER_MERGED||variant==WRONG_SEED||variant==NOT_FULL));
  if(variant==LATE_SETTLEMENT) {
   q[0].done(q[0].arg);nq=0;
   assert(rc_registry_completed_native_guard_before(registry)>captured);
  }
  assert(!!rc_registry_unresolved_guard(registry).id==(variant==UNRESOLVED||variant==UNSTAMPED));
  ResourceCommandEffects *seed=command(seed_at.scene,seed_at.ordinal);
  assert(resource_effects_add_pinned_image(seed,91,&plane,1)==RC_REGISTRY_OK);
  seal(seed_at.scene,seed_at.ordinal);
  ResourceCommandEffects *previous=resource_effects_enter(seed);
  resource_effects_emitted();
  assert(resource_effects_image_prepare_pinned(91,&plane,1)>0);
  RcRegistryWrite hold;
  assert(rc_registry_image_hold_begin_extents(registry,91,&plane,1,&hold)==RC_REGISTRY_OK);
  resource_effects_image_written_interval(91,plane);
  resource_effects_image_owned_interval(91,plane,hold);
  assert(resource_effects_image_emitted_intervals(91,&plane,&hold,1,seed_at,1));
  RcSourceRange fragments=plane.range;
  if(variant==NOT_FULL) fragments.size--;
  const RcRegistryNativeImageWrite initialized={{plane,hold},&fragments,1};
  assert(rc_registry_native_image_write_fragments(registry,91,&initialized,1,seed_at)==RC_REGISTRY_OK);
  resource_effects_recorded(seed,1);
  resource_effects_leave(previous);
  handoff(seed_at.scene,seed_at.ordinal);
  seal(read_at.scene,read_at.ordinal);
  const RcRegistryNativeImageOrder order={.initialized=variant==WRONG_SEED?(RcRegistryPosition){3,3}:seed_at,
      .recording=recording,.completed_opaque_before=captured};
  RcRegistryNativeImageFailure failure={0};
  const int loaded=rc_registry_native_image_resident_covers_ordered(registry,91,&hold,1,&plane,1,read_at,&order,&failure);
  assert(loaded==(variant==EARLIER_MERGED||variant==CANCELED));
  if(loaded) assert(failure.earlier_opaque.id==captured && failure.earlier_opaque_position.scene==(variant==CANCELED?1:2));
  assert(!rc_registry_native_image_resident_covers(registry,91,&hold,1,&plane,1,read_at));
  assert(rc_registry_read_range_at(registry,(RcSourceRange){22,12,16},read_at)==RC_REGISTRY_BLOCKED);
  resource_effects_release(seed);
  for(unsigned i=0;i<nq;i++)q[i].cancel(q[i].arg,0);
  nq=0;
  rc_registry_destroy(registry);
 }
 puts("seven completed opaque frontier controls over the actual registry");
}

int main(void){
 completed_opaque_seed_frontier();
 registry=rc_registry_create((RcRegistryConfig){64,64,8});assert(registry);
 RcRegistryHandle image=source(0x1000),buffer=source(0x2010),gap=source(0x2040);
 ResourceCommandEffects *a=command(1,3);
 resource_effects_add(a,(RcSourceRange){1,0x1000,128},(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE);seal(1,3);
 ResourceCommandEffects *b=command(1,5);
 resource_effects_add(b,(RcSourceRange){1,0x1000,128},(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE);seal(1,5);
 assert(rc_registry_stats(registry).writers==1 && !visible(image));
 resource_effects_release(a);assert(!visible(image)); // canceled earlier declaration cannot cancel later owner.
 ResourceCommandEffects *old=resource_effects_enter(b);
 assert(resource_effects_image_prepare(7,0x1000,128));resource_effects_image_written(7,0x1000);
 resource_effects_leave(old);resource_effects_release(b);assert(nq==1);
 handoff(1,5);q[0].done(q[0].arg);nq=0;assert(!visible(image));
 assert(rc_registry_reconcile_cpu(registry,(RcSourceRange){1,0x1000,128})==RC_REGISTRY_OK);
 a=command(2,3);resource_effects_add(a,(RcSourceRange){1,0x1000,128},(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE);seal(2,3);
 old=resource_effects_enter(a);RcRegistryWrite hold={0};
 {RESOURCE_IMAGE_SCOPE(scope,2);resource_image_prepare(7,0x1000,128);
  {RESOURCE_IMAGE_SCOPE(nested,2);resource_image_written(7,0x1000);} // nested helper has no matching own preparation.
  assert(a->claims->actual && !a->claims->actual->recorded);
  assert(rc_registry_hold_begin(registry,(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE,&hold)==RC_REGISTRY_OK);
  assert(rc_registry_image_hold_bind(registry,hold,7)==RC_REGISTRY_OK);
  resource_image_written(7,0x1000);resource_image_owned(7,0x1000,hold);}
 resource_effects_leave(old);resource_effects_release(a);assert(!nq && !visible(image));
 assert(rc_registry_stats(registry).writers==1); // persistent hold, not one pending ticket per draw.
 assert(rc_registry_hold_release(registry,hold,1)==RC_REGISTRY_OK);assert(visible(image));
 a=command(3,3);resource_effects_add(a,(RcSourceRange){1,0x2010,16},(RcSourceRange){1,0x2000,128},RC_REGISTRY_BUFFER);seal(3,3);
 assert(!visible(buffer)&&visible(gap));old=resource_effects_enter(a);
 assert(resource_effects_buffer_prepare(0x2000,128,1));resource_effects_buffers_commit();resource_effects_leave(old);
 resource_effects_release(a);handoff(3,3);assert(nq==1);q[0].done(q[0].arg);nq=0;
 assert(visible(buffer)&&visible(gap));
 a=command(4,3);resource_effects_add(a,(RcSourceRange){1,0x2010,16},(RcSourceRange){1,0x2000,128},RC_REGISTRY_BUFFER);seal(4,3);
 old=resource_effects_enter(a);assert(resource_effects_buffer_prepare(0x2000,128,0));resource_effects_leave(old);
 resource_effects_release(a);assert(!nq && visible(buffer)); // preparation alone is not a recorded write.
 a=command(5,3);resource_effects_add(a,(RcSourceRange){1,0x2010,16},(RcSourceRange){1,0x2000,128},RC_REGISTRY_BUFFER);seal(5,3);
 old=resource_effects_enter(a);resource_effects_buffer_prepare(0x2000,128,0);resource_effects_buffers_commit();resource_effects_leave(old);
 resource_effects_release(a);assert(nq==1);q[0].cancel(q[0].arg,1);nq=0;assert(!visible(buffer));
 assert(rc_registry_reconcile_cpu(registry,(RcSourceRange){1,0,UINT64_MAX})==RC_REGISTRY_OK);
 assert(!rc_registry_stats(registry).writers && !shared_images);
 // Loaded semantics report a write, while carried reflection is empty/readonly. Production consumer selects
 // unknown authority; only an actual emitted command may retain it beyond cancellation.
 GfxShader missing={.classification=RC_EFFECT_WRITES_BUFFER,.reflection={0}};
 a=command(6,3);EffectDeclaration declaration={.commands=a};semantic_stage(&declaration,&missing);seal(6,3);
 assert(!visible(buffer)&&effect_stats.opaque_stages==1);
 resource_effects_release(a);assert(!nq&&visible(buffer));
 a=command(7,3);declaration.commands=a;semantic_stage(&declaration,&missing);seal(7,3);
 old=resource_effects_enter(a);resource_effects_opaque_commit();resource_effects_leave(old);
 resource_effects_release(a);handoff(7,3);assert(nq==1);q[0].done(q[0].arg);nq=0;
 assert(!visible(buffer)&&rc_registry_stats(registry).writer_foreign==1);
 assert(rc_registry_reconcile_cpu(registry,(RcSourceRange){1,0,UINT64_MAX})==RC_REGISTRY_OK);
 missing.classification=0;a=command(8,3);declaration.commands=a;semantic_stage(&declaration,&missing);seal(8,3);
 assert(visible(buffer)&&effect_stats.readonly_stages==1);resource_effects_release(a);assert(!nq);
 // A 43-byte GPU descriptor may have a 48-byte robust2 write envelope. Its empty marker must never erase
 // the five-byte tail of the actual claim. Check both the previous marker shape and the aligned owner shape.
 RcRegistryHandle tail=source(0x402b),outside=source(0x4030);
 for(unsigned pass=0;pass<4;pass++){
  uint64_t scene=9+pass;a=command(scene,3);
  resource_effects_empty(a,(RcSourceRange){1,0x4000,pass?48:43});
  resource_effects_add(a,(RcSourceRange){1,0x4000,48},(RcSourceRange){1,0x4000,48},RC_REGISTRY_BUFFER);seal(scene,3);
  assert(!visible(tail)&&visible(outside));old=resource_effects_enter(a);
  assert(resource_effects_buffer_prepare(0x4000,48,pass==2));
  if(pass!=1)resource_effects_buffers_commit();
  resource_effects_leave(old);resource_effects_release(a);
  if(pass==1)assert(!nq&&visible(tail)); // a prepared-but-canceled command releases the whole envelope.
  else{
   assert(nq==1);handoff(scene,3);
   if(pass==3)q[0].cancel(q[0].arg,1);else q[0].done(q[0].arg);
   nq=0;assert(visible(tail)==(pass==2)&&visible(outside));
  }
  assert(rc_registry_reconcile_cpu(registry,(RcSourceRange){1,0x4000,48})==RC_REGISTRY_OK);
 }
 // Frontend enter/leave does not mean a draw was emitted. Its unresolved shared position survives until
 // actual worker recording, which can certify a subsequent input before the whole group is released.
 a=command(13,3);resource_effects_add(a,(RcSourceRange){1,0x1000,128},(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE);seal(13,3);
 b=command(13,9);resource_effects_add(b,(RcSourceRange){1,0x1000,128},(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE);seal(13,9);
 RcRegistryImageBinding binding={.image=7};
 assert(rc_registry_hold_begin(registry,(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE,&binding.hold)==RC_REGISTRY_OK);
 assert(rc_registry_image_hold_bind(registry,binding.hold,7)==RC_REGISTRY_OK);
 RcRegistryBindingObservation observation;
 old=resource_effects_enter(a);resource_effects_leave(old);resource_effects_recorded(a,0);
 assert(rc_registry_binding_begin_image(registry,image,1,(RcRegistryPosition){13,4},binding,&observation)!=RC_REGISTRY_OK);
 old=resource_effects_enter(a);assert(resource_effects_image_prepare(7,0x1000,128));
 resource_effects_image_written(7,0x1000);resource_effects_image_owned(7,0x1000,binding.hold);resource_effects_leave(old);
 assert(rc_registry_binding_begin_image(registry,image,1,(RcRegistryPosition){13,4},binding,&observation)!=RC_REGISTRY_OK);
 resource_effects_recorded(a,1);
 assert(rc_registry_binding_begin_image(registry,image,1,(RcRegistryPosition){13,4},binding,&observation)==RC_REGISTRY_OK);
 assert(observation.next_read.scene==13&&observation.next_read.ordinal==8);
 resource_effects_release(a);assert(!nq);
 assert(rc_registry_binding_begin_image(registry,image,1,(RcRegistryPosition){13,4},binding,&observation)==RC_REGISTRY_OK);
 resource_effects_release(b);assert(!nq);
 assert(rc_registry_hold_release(registry,binding.hold,1)==RC_REGISTRY_OK);assert(visible(image));
 // A captured hold can retire before the actual command's finish. That write must retain completion work,
 // rather than cancel its broad shared claim merely because an earlier notification marked it owned.
 a=command(14,3);resource_effects_add(a,(RcSourceRange){1,0x1000,128},(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE);seal(14,3);
 assert(rc_registry_hold_begin(registry,(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE,&binding.hold)==RC_REGISTRY_OK);
 assert(rc_registry_image_hold_bind(registry,binding.hold,7)==RC_REGISTRY_OK);
 old=resource_effects_enter(a);assert(resource_effects_image_prepare(7,0x1000,128));
 resource_effects_image_written(7,0x1000);resource_effects_image_owned(7,0x1000,binding.hold);resource_effects_leave(old);
 assert(rc_registry_hold_release(registry,binding.hold,1)==RC_REGISTRY_OK);
 resource_effects_recorded(a,1);resource_effects_recorded(a,0);resource_effects_release(a);assert(nq==1&&!visible(image));
 handoff(14,3);q[0].done(q[0].arg);nq=0;assert(!visible(image));
 assert(rc_registry_reconcile_cpu(registry,(RcSourceRange){1,0x1000,128})==RC_REGISTRY_OK);
 // An actual command with unavailable attachment capture is unknown execution, never cancellation.
 a=command(15,3);resource_effects_add(a,(RcSourceRange){1,0x1000,128},(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE);seal(15,3);
 resource_effects_recorded(a,1);resource_effects_recorded(a,0);resource_effects_release(a);assert(nq==1&&!visible(image));
 handoff(15,3);q[0].done(q[0].arg);nq=0;assert(!visible(image));
 assert(rc_registry_reconcile_cpu(registry,(RcSourceRange){1,0x1000,128})==RC_REGISTRY_OK);
 a=command(16,3);resource_effects_add(a,(RcSourceRange){1,0x1000,128},(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE);seal(16,3);
 old=resource_effects_enter(a);resource_effects_leave(old);resource_effects_recorded(a,0);
 resource_effects_release(a);assert(!nq&&visible(image));
 // The attachment hook can retain an actual image with an unavailable ownership hold. Reporting hold zero
 // cannot discard the real write or certify a typed receipt; it needs ordinary unknown completion.
 a=command(17,3);resource_effects_add(a,(RcSourceRange){1,0x1000,128},(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE);seal(17,3);
 old=resource_effects_enter(a);assert(resource_effects_image_prepare(7,0x1000,128));
 resource_effects_image_written(7,0x1000);resource_effects_image_owned(7,0x1000,(RcRegistryWrite){0});resource_effects_leave(old);
 resource_effects_recorded(a,1);resource_effects_release(a);assert(nq==1&&!visible(image));
 handoff(17,3);q[0].done(q[0].arg);nq=0;assert(!visible(image));
 assert(rc_registry_reconcile_cpu(registry,(RcSourceRange){1,0x1000,128})==RC_REGISTRY_OK);
 // Losing typed image identity must not erase the still-live broad range owner or manufacture FOREIGN bytes.
 a=command(18,3);resource_effects_add(a,(RcSourceRange){1,0x1000,128},(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE);seal(18,3);
 assert(rc_registry_hold_begin(registry,(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE,&binding.hold)==RC_REGISTRY_OK);
 assert(rc_registry_image_hold_bind(registry,binding.hold,7)==RC_REGISTRY_OK);
 rc_registry_image_hold_forget(registry,binding.hold);
 assert(!rc_registry_image_binding_current(registry,binding));
 assert(rc_registry_image_hold_covers(registry,binding.hold,(RcSourceRange){1,0x1000,128}));
 old=resource_effects_enter(a);assert(resource_effects_image_prepare(8,0x1000,128));
 resource_effects_image_written(8,0x1000);resource_effects_image_owned(8,0x1000,binding.hold);
 resource_effects_emitted();resource_effects_leave(old);resource_effects_recorded(a,0);
 assert(rc_registry_binding_begin_image(registry,image,1,(RcRegistryPosition){18,4},binding,&observation)!=RC_REGISTRY_OK);
 resource_effects_release(a);assert(!nq && !visible(image));
 assert(rc_registry_stats(registry).writer_holds==1 && !rc_registry_stats(registry).writer_foreign);
 assert(rc_registry_hold_release(registry,binding.hold,1)==RC_REGISTRY_OK);assert(visible(image));
 // A substituted dispatch declares unknown image coverage but writes one actual output. Omitting its written
 // notification reproduces whole-domain FOREIGN; forwarding prepare/written/owned retains only the live target.
 for(unsigned forwarded=0;forwarded<2;forwarded++){
  uint64_t scene=19+forwarded;
  a=command(scene,3);resource_effects_add(a,(RcSourceRange){1,0,UINT64_MAX},(RcSourceRange){1,0,UINT64_MAX},RC_REGISTRY_IMAGE);seal(scene,3);
  assert(rc_registry_hold_begin(registry,(RcSourceRange){1,0x1000,128},RC_REGISTRY_IMAGE,&binding.hold)==RC_REGISTRY_OK);
  assert(rc_registry_image_hold_bind(registry,binding.hold,7)==RC_REGISTRY_OK);
  old=resource_effects_enter(a);
  {RESOURCE_IMAGE_SCOPE(scope,scene);resource_image_prepare(7,0x1000,128);
   resource_effects_emitted();
   if(forwarded)resource_image_written(7,0x1000);
   resource_image_owned(7,0x1000,binding.hold);}
  resource_effects_leave(old);resource_effects_recorded(a,0);resource_effects_release(a);
  if(!forwarded){
   assert(nq==1);handoff(scene,3);q[0].done(q[0].arg);nq=0;
   assert(!visible(buffer) && rc_registry_stats(registry).writer_foreign==1);
  }else{
   assert(!nq && visible(buffer) && !visible(image));
   assert(rc_registry_stats(registry).writer_holds==1 && !rc_registry_stats(registry).writer_foreign);
  }
  assert(rc_registry_hold_release(registry,binding.hold,1)==RC_REGISTRY_OK);
  assert(rc_registry_reconcile_cpu(registry,(RcSourceRange){1,0,UINT64_MAX})==RC_REGISTRY_OK);
  assert(visible(buffer)&&visible(image));
 }
 // A GPU-only substitution still reports its exact output to the declaration owner, while its scoped legacy
 // record has no CPU reservation. Its actual completion must not poison unrelated CPU sampled sources.
 RcRegistryObservation image_before,buffer_before,image_after,buffer_after;
 assert(rc_registry_observe(registry,image,1,&image_before)==RC_REGISTRY_OK);
 assert(rc_registry_observe(registry,buffer,1,&buffer_before)==RC_REGISTRY_OK);
 a=command(21,3);resource_effects_add(a,(RcSourceRange){1,0,UINT64_MAX},(RcSourceRange){1,0,UINT64_MAX},RC_REGISTRY_IMAGE);seal(21,3);
 old=resource_effects_enter(a);
 const uint64_t gpu_only=UINT64_C(0xf000000000001000);
 RcRegistryDiagnostics diagnostic_before,diagnostic_after;
 rc_registry_diagnostics(registry,&diagnostic_before);
 {RESOURCE_IMAGE_SCOPE(scope,21);resource_image_prepare(99,gpu_only,128);
  assert(scope.writes && !scope.writes->ticket.id);
  resource_effects_emitted();resource_image_written(99,gpu_only);}
 resource_effects_leave(old);resource_effects_recorded(a,0);resource_effects_release(a);
 handoff(21,3);for(unsigned i=0;i<nq;i++)q[i].done(q[i].arg);nq=0;
 assert(visible(buffer)&&visible(image));
 assert(rc_registry_observe(registry,image,1,&image_after)==RC_REGISTRY_OK);
 assert(rc_registry_observe(registry,buffer,1,&buffer_after)==RC_REGISTRY_OK);
 assert(image_after.content_revision==image_before.content_revision && buffer_after.content_revision==buffer_before.content_revision);
 assert(image_after.revision!=image_before.revision && buffer_after.revision!=buffer_before.revision);
 assert(rc_registry_stats(registry).writer_foreign==1);
 rc_registry_diagnostics(registry,&diagnostic_after);
 assert(diagnostic_after.counts[RC_REGISTRY_DIAG_MISSING_IMAGE]==diagnostic_before.counts[RC_REGISTRY_DIAG_MISSING_IMAGE]);
 assert(rc_registry_reconcile_cpu(registry,(RcSourceRange){1,gpu_only,128})==RC_REGISTRY_OK);
 assert(!rc_registry_stats(registry).writers);
 rc_registry_destroy(registry);
 registry=rc_registry_create((RcRegistryConfig){16,1,4});assert(registry);
 a=command(1,3);resource_effects_add(a,(RcSourceRange){1,0x3000,256},(RcSourceRange){1,0x3000,256},RC_REGISTRY_BUFFER);seal(1,3);
 old=resource_effects_enter(a);resource_effects_buffer_prepare(0x3000,16,0);resource_effects_buffer_prepare(0x3080,16,0);
 resource_effects_buffers_commit();resource_effects_leave(old);resource_effects_release(a);handoff(1,3);
 assert(nq==1);q[0].done(q[0].arg);nq=0;
 RcRegistryStats stats=rc_registry_stats(registry);
 assert(stats.completion_range_refusals==1 && stats.writer_foreign==1 && !stats.writer_submitted);
 assert(rc_registry_reconcile_cpu(registry,(RcSourceRange){1,0x3000,256})==RC_REGISTRY_OK);
 rc_registry_destroy(registry);
 puts("ordered command effects: shared images, cancellation, persistent ownership, exact buffer effects and abandoned execution passed");
}
'''
env=dict(os.environ,PATH=str(CC.parent)+os.pathsep+os.environ.get('PATH',''))
with tempfile.TemporaryDirectory(prefix='command-effects-',dir='E:\\OOT Remake Recomp Project\\.worktrees\\resource-path\\build\\resource-core-hybrid-canonical-frontier') as tmp:
 path=Path(tmp)/'check.c';path.write_text(prefix+source+image+semantic+tests);exe=Path(tmp)/'check.exe'
 subprocess.run([str(CC),'-std=gnu11','-O1','-Wall','-Wextra','-Werror','-fsanitize=undefined','-fsanitize-trap=all','-DRC_REGISTRY_SINGLE_THREADED','-I','E:\\OOT Remake Recomp Project\\.worktrees\\resource-path\\build\\resource-core-hybrid-canonical-frontier\\lane\\runtime','-I',str(ROOT/'runtime'),str(path),'E:\\OOT Remake Recomp Project\\.worktrees\\resource-path\\build\\resource-core-hybrid-canonical-frontier\\lane\\runtime\\resource_core_registry.c','-o',str(exe)],env=env,check=True)
 subprocess.run([str(exe)],env=env,check=True)
 # Negative control changes only the historical GPU-only early return in this generated host fixture.
 old_image=image.replace('if (!image_scope || !image || !size) return;',
     'if (!image_scope || !image || !size || nvn_gpu_only(addr)) return;',1)
 assert old_image!=image
 old_tests=tests.replace('assert(scope.writes && !scope.writes->ticket.id);','')
 path.write_text(prefix+source+old_image+semantic+old_tests)
 subprocess.run([str(CC),'-std=gnu11','-O1','-Wall','-Wextra','-Werror','-fsanitize=undefined','-fsanitize-trap=all','-DRC_REGISTRY_SINGLE_THREADED','-I','E:\\OOT Remake Recomp Project\\.worktrees\\resource-path\\build\\resource-core-hybrid-canonical-frontier\\lane\\runtime','-I',str(ROOT/'runtime'),str(path),'E:\\OOT Remake Recomp Project\\.worktrees\\resource-path\\build\\resource-core-hybrid-canonical-frontier\\lane\\runtime\\resource_core_registry.c','-o',str(exe)],env=env,check=True)
 result=subprocess.run([str(exe)],env=env,capture_output=True,text=True)
 assert result.returncode and 'visible(buffer)&&visible(image)' in result.stderr, result.stderr
 print('Negative control: GPU-only early return reproduces unrelated CPU-source exclusion')
 # The former completion path changed every source in the broad reservation, even when actual writes were
 # narrowed correctly. Exercise that independently from the notification bug through the real adapter above.
 registry=Path('E:\\OOT Remake Recomp Project\\.worktrees\\resource-path\\build\\resource-core-hybrid-canonical-frontier\\lane\\runtime\\resource_core_registry.c').read_text()
 old_registry=registry.replace('if (precise) invalidate_topology(r, whole);\n    else invalidate(r, whole);','invalidate(r, whole);',1)
 assert old_registry!=registry
 old_path=Path(tmp)/'registry.c';old_path.write_text(old_registry)
 path.write_text(prefix+source+image+semantic+tests)
 subprocess.run([str(CC),'-std=gnu11','-O1','-Wall','-Wextra','-Werror','-fsanitize=undefined','-fsanitize-trap=all','-DRC_REGISTRY_SINGLE_THREADED','-I','E:\\OOT Remake Recomp Project\\.worktrees\\resource-path\\build\\resource-core-hybrid-canonical-frontier\\lane\\runtime','-I',str(ROOT/'runtime'),str(path),str(old_path),'-o',str(exe)],env=env,check=True)
 result=subprocess.run([str(exe)],env=env,capture_output=True,text=True)
 assert result.returncode and 'image_after.content_revision==image_before.content_revision' in result.stderr, result.stderr
 print('Negative control: broad completion reproduces unrelated CPU-content version changes')
