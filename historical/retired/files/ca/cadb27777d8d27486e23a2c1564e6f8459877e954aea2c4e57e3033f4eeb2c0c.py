from pathlib import Path
from difflib import unified_diff
p=Path('tests/resource_command_effects_check.py')
before=p.read_text()
new=before
test=r'''static void bound_whole_image_fate(void) {
 const RcInterval interval={UINT64_C(0xf000000000001000),7,{6,0,0x2000}};
 const RcRegistryPosition output={1,5},next_read={2,2};
 enum { WHOLE, PARTIAL, CANCELED, UNCERTAIN, SKIPPED };
 for (int mode=WHOLE;mode<=SKIPPED;mode++) {
  registry=rc_registry_create((RcRegistryConfig){8,8,4});assert(registry);
  ResourceCommandEffects *e=command(output.scene,output.ordinal);
  assert(resource_effects_add_intervals(e,&interval,1,&interval,1,RC_REGISTRY_IMAGE)==RC_REGISTRY_OK);
  seal(output.scene,output.ordinal);
  RcRegistryImageWriteExtent owner={.interval=interval};
  assert(rc_registry_image_hold_begin_extents(registry,778,&interval,1,&owner.hold)==RC_REGISTRY_OK);
  ResourceCommandEffects *prior=resource_effects_enter(e);
  {RESOURCE_IMAGE_SCOPE(scope,output.scene);
   resource_image_prepare_mapped(778,interval.address,interval.range.size,&interval,1);
   if (mode!=SKIPPED) {
    resource_image_written(778,interval.address);
    resource_image_owned_mapped(778,interval.address,&interval,&owner.hold,1);
    assert(rc_registry_native_image_written(registry,778,&interval,&owner.hold,1,output));
    if (mode!=PARTIAL) assert(rc_registry_native_image_whole_written(registry,778,&owner,1,output));
   }
  }
  resource_effects_leave(prior);
  resource_effects_release(e);
  const unsigned owns_fate=mode!=PARTIAL&&mode!=SKIPPED;
  assert(nq==owns_fate);
  if (mode==WHOLE||mode==UNCERTAIN) handoff(output.scene,output.ordinal);
  if (mode==WHOLE) q[0].done(q[0].arg);
  else if (owns_fate) q[0].cancel(q[0].arg,mode==UNCERTAIN);
  nq=0;
  seal(next_read.scene,next_read.ordinal);
  handoff(next_read.scene,1);
  RcRegistryResult move=rc_registry_native_image_relocate(registry,778,779,&owner,1,output,next_read);
  assert((move==RC_REGISTRY_OK)==(mode==WHOLE));
  assert(rc_registry_native_image_covers(registry,779,&interval,1,next_read)==(mode==WHOLE));
  assert(rc_registry_stats(registry).writer_foreign==(unsigned)(mode==UNCERTAIN));
  rc_registry_destroy(registry);
 }
}
'''
key='static void sampled_input_before_gpa(void){'
assert new.count(key)==1
new=new.replace(key,test+key)
new=new.replace(' projected_native_image_fate();\n',' projected_native_image_fate();\n bound_whole_image_fate();\n')
stage=Path('build/private-native-image-relocate')
(stage/'effect-tests.patch').write_bytes(''.join(unified_diff(before.splitlines(keepends=True),new.splitlines(keepends=True),
    'a/'+p.as_posix(),'b/'+p.as_posix())).encode())
new=new.replace("ROOT=Path(__file__).resolve().parents[1]", "ROOT=Path.cwd(); OVERLAY=ROOT/'build/private-native-image-relocate/edit/runtime'")
new=new.replace("ROOT/'runtime/resource_command_effects.c'","OVERLAY/'resource_command_effects.c'")
new=new.replace("ROOT/'runtime/resource_core_registry.c'","OVERLAY/'resource_core_registry.c'")
new=new.replace("'-I',str(ROOT/'runtime')","'-I',str(OVERLAY),'-I',str(ROOT/'runtime')")
new=new.replace('#include "resource_command_effects.h"','#include "resource_core_registry.h"\n#include "resource_command_effects.h"',1)
(stage/p.name).write_text(new)
