"""Check the actual registry with completed, late, mixed and canceled opaque commands."""
from hashlib import sha256
from pathlib import Path
import json
import os
import runpy
import sys

HERE=Path(__file__).resolve().parent
WORKTREE=HERE.parents[1]
BASE=HERE.parent/"resource-core-hybrid-12d/baseline-60e58dbb"
LANE=HERE/"lane/runtime"
sys.path.insert(0,str(BASE/"tests"))
sys.path.insert(1,str(WORKTREE/"tests"))
os.environ["CC"]="C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"

control=r'''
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
      .completed_opaque_before=captured};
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
'''
path=BASE/"tests/resource_command_effects_check.py"
src=path.read_text(encoding="utf8").split("draw=(ROOT/",1)[0]
src=src.replace("ROOT=Path(__file__).resolve().parents[1]", f"ROOT=Path({str(BASE)!r})")
src=src.replace("(ROOT/'runtime/resource_command_effects.c')",f"Path({str(LANE/'resource_command_effects.c')!r})")
fixture={}
exec(src,fixture)
prefix=fixture["prefix"].replace('#include "resource_command_effects.h"','#include <string.h>\n#include "resource_core_registry.h"\n#include "resource_command_effects.h"')
prefix=prefix.replace('#define rc_registry_runtime() registry',
    'static RcRegistry *test_registry(void) {return registry;}\n#define rc_registry_runtime() test_registry()')
helpers=r'''
int vk_regular_buffer_trace(void) {return 0;}
static ResourceCommandEffects *command(uint64_t scene,uint64_t ordinal){
 assert(rc_registry_declare_through(registry,(RcRegistryPosition){scene,ordinal-1})==RC_REGISTRY_OK);
 return resource_effects_create((RcRegistryPosition){scene,ordinal});
}
static void seal(uint64_t scene,uint64_t ordinal){
 assert(rc_registry_declare_through(registry,(RcRegistryPosition){scene,ordinal})==RC_REGISTRY_OK);
}
static void handoff(uint64_t scene,uint64_t ordinal){
 assert(rc_registry_handoff_through(registry,(RcRegistryPosition){scene,ordinal})==RC_REGISTRY_OK);
}
'''
test=HERE/"host-command-effects.c"
test.write_text(prefix+fixture["source"]+"\n"+fixture["image"]+"\n"+helpers+control+
    "\nint main(void){completed_opaque_seed_frontier(); return 0;}\n",encoding="utf8")
headers=HERE/"host-headers"
headers.mkdir(exist_ok=True)
accepted=HERE.parent/"resource-core-hybrid-scene-parts/lane/runtime/resource_command_effects.h"
(headers/accepted.name).write_bytes(accepted.read_bytes())
import subprocess
compiler=Path(os.environ["CC"])
executable=test.with_suffix(".exe")
env=dict(os.environ,PATH=str(compiler.parent)+os.pathsep+os.environ["PATH"])
subprocess.run([str(compiler),"-std=gnu11","-O1","-Wall","-Wextra","-Werror","-fsanitize=undefined","-fsanitize-trap=all",
                "-DRC_REGISTRY_SINGLE_THREADED","-I",str(LANE),"-I",str(headers),"-I",str(BASE/"runtime"),
                str(test),str(LANE/"resource_core_registry.c"),"-o",str(executable)],env=env,check=True)
subprocess.run([str(executable)],env=env,check=True)
(HERE/"host-check.json").write_text(json.dumps({"cases":7,"status":"passed","registry":sha256((LANE/'resource_core_registry.c').read_bytes()).hexdigest(),
     "effects":sha256((LANE/'resource_command_effects.c').read_bytes()).hexdigest()},indent=2)+"\n",encoding="utf8")

