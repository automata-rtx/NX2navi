"""Run exact registry and attachment-view checks for the resolved native LOAD."""
from pathlib import Path
import hashlib
import json
import os
import runpy
import subprocess
import sys
import tempfile


here = Path(__file__).resolve().parent
repository = here.parents[2]
lane = here.parent / 'lane/runtime'
donor = repository / 'tests/resource_command_effects_check.py'
sys.path.insert(0, str(repository / 'tests'))

order_control = r'''
static void earlier_opaque_native_order(void) {
 const RcInterval plane={0xf002000003f48e00ull,9,{8,0x3f48e00,128}};
 const RcRegistryPosition seed_at={1,5}, read_at={1,10};
 const RcRegistryNativeRecording recording={17,0x400010};
 const RcRegistryNativeImageOrder same={seed_at,recording};
 enum {EARLIER, LATER, UNRECORDED, OTHER_PART, OTHER_COMMAND, FOREIGN, REPLACED_SCOPE};
 for (unsigned check=EARLIER;check<=REPLACED_SCOPE;++check) {
  registry=rc_registry_create((RcRegistryConfig){16,24,4});assert(registry);
  const RcRegistryPosition opaque_at={1,check==LATER?7:3};
  ResourceCommandEffects *opaque,*seed;
  RcRegistryWrite guard, hold;
  if (check!=LATER) {
   opaque=command(1,opaque_at.ordinal);
   assert(resource_effects_opaque_intervals(opaque,&guard)==RC_REGISTRY_OK);
  }
  seed=command(1,seed_at.ordinal);
  assert(resource_effects_add_pinned_image(seed,91,&plane,1)==RC_REGISTRY_OK);
  if (check==LATER) {
   opaque=command(1,opaque_at.ordinal);
   assert(resource_effects_opaque_intervals(opaque,&guard)==RC_REGISTRY_OK);
  }
  seal(1,read_at.ordinal);
  ResourceCommandEffects *previous=resource_effects_enter(opaque);
  assert(!rc_registry_record_opaque_native(registry,guard,seed_at,recording));
  resource_effects_emitted();
  RcRegistryNativeRecording actual=recording;
  if (check==OTHER_PART) actual.part++;
  if (check==OTHER_COMMAND) actual.command++;
  if (check!=UNRECORDED) resource_effects_record_opaque_part(actual);
  resource_effects_leave(previous);
  if (check==FOREIGN) assert(rc_registry_write_guard_accumulate(registry,guard)==RC_REGISTRY_OK);
  previous=resource_effects_enter(seed);
  resource_effects_emitted();
  assert(resource_effects_image_prepare_pinned(91,&plane,1)>0);
  assert(rc_registry_image_hold_begin_extents(registry,91,&plane,1,&hold)==RC_REGISTRY_OK);
  resource_effects_image_written_interval(91,plane);
  resource_effects_image_owned_interval(91,plane,hold);
  assert(resource_effects_image_emitted_intervals(91,&plane,&hold,1,seed_at,1));
  const RcRegistryNativeImageWrite initialized={{plane,hold},&plane.range,1};
  assert(rc_registry_native_image_write_fragments(registry,91,&initialized,1,seed_at)==RC_REGISTRY_OK);
  resource_effects_recorded(seed,1);
  resource_effects_leave(previous);
  RcRegistryNativeImageFailure failure={0};
  RcRegistryNativeImageOrder candidate=same;
  if (check==REPLACED_SCOPE) candidate.recording.part++;
  int loaded=rc_registry_native_image_resident_covers_ordered(registry,91,&hold,1,&plane,1,read_at,&candidate,&failure);
  assert(loaded==(check==EARLIER));
  if (loaded) assert(failure.earlier_opaque.id==guard.id && failure.earlier_opaque_position.ordinal==opaque_at.ordinal);
  if (!loaded) assert(failure.cause == RC_NATIVE_IMAGE_BLOCK_GUARD);
  assert(!rc_registry_native_image_resident_covers(registry,91,&hold,1,&plane,1,read_at));
  assert(rc_registry_read_range_at(registry,(RcSourceRange){22,12,16},read_at)==RC_REGISTRY_BLOCKED);
  resource_effects_release(seed);
  resource_effects_release(opaque);
  for (unsigned i=0;i<nq;i++) q[i].cancel(q[i].arg,0);
  nq=0;
  rc_registry_destroy(registry);
 }
}
'''

source = donor.read_text()
source = source.replace("ROOT=Path(__file__).resolve().parents[1]", f"ROOT=Path({str(repository)!r})")
source = source.replace("(ROOT/'runtime/resource_command_effects.c')", f"Path({str(lane/'resource_command_effects.c')!r})")
source = source.replace("str(ROOT/'runtime/resource_core_registry.c')", repr(str(lane/'resource_core_registry.c')))
source = source.replace("(ROOT/'runtime/resource_core_registry.c')", f"Path({str(lane/'resource_core_registry.c')!r})")
source = source.replace("str(ROOT/'runtime'),str(path)", f"{str(lane)!r},'-I',str(ROOT/'runtime'),str(path)")
source = source.replace('int main(void){', order_control + '\nint main(void){', 1)
source = source.replace(' normalized();', ' earlier_opaque_native_order();\n normalized();', 1)
assert source.count(' earlier_opaque_native_order();') == 1

runtime = (lane / 'vk_exec.c').read_text()
shape = runtime[runtime.index('static int attachment_same_plane('):runtime.index('static int revalidate_attachment_loads(')]
prefix = r'''
#include <assert.h>
#include <vulkan/vulkan_core.h>
typedef struct {VkImage image; VkFormat format; VkImageAspectFlags aspect; unsigned levels,layers,depth,width,height,samples;} VkTexImage;
typedef struct {VkImage image; VkFormat format; VkImageAspectFlags aspect; VkImageViewType view_type;
 unsigned blocks,is3d,level,base_layer,layers,width,height,samples;} VkExecTarget;
'''
test = r'''
int main(void) {
 VkTexImage image={(VkImage)(uintptr_t)99,VK_FORMAT_D32_SFLOAT,VK_IMAGE_ASPECT_DEPTH_BIT,1,1,1,37,23,1};
 VkExecTarget target={image.image,image.format,image.aspect,VK_IMAGE_VIEW_TYPE_2D,0,0,0,0,1,37,23,1};
 assert(attachment_same_plane(&target,&image));
 target.aspect=VK_IMAGE_ASPECT_STENCIL_BIT;
 assert(!attachment_same_plane(&target,&image));target.aspect=image.aspect;
 target.format=VK_FORMAT_D24_UNORM_S8_UINT;
 assert(!attachment_same_plane(&target,&image));target.format=image.format;
 target.level=1;assert(!attachment_same_plane(&target,&image));target.level=0;
 target.base_layer=1;assert(!attachment_same_plane(&target,&image));target.base_layer=0;
 target.layers=2;assert(!attachment_same_plane(&target,&image));target.layers=1;
 target.samples=4;assert(!attachment_same_plane(&target,&image));target.samples=1;
 target.view_type=VK_IMAGE_VIEW_TYPE_2D_ARRAY;assert(!attachment_same_plane(&target,&image));target.view_type=VK_IMAGE_VIEW_TYPE_2D;
 target.image=(VkImage)(uintptr_t)100;assert(!attachment_same_plane(&target,&image));
}
'''

with tempfile.TemporaryDirectory(prefix='attachment-order-', dir=here) as temporary:
    root = Path(temporary)
    effects = root / 'effects.py'
    effects.write_text(source, encoding='utf-8')
    runpy.run_path(str(effects), run_name='__main__')
    file = root / 'shape.c'
    file.write_text(prefix + shape + test, encoding='utf-8')
    compiler = Path(os.environ['CC'])
    env = dict(os.environ, PATH=str(compiler.parent) + os.pathsep + os.environ['PATH'])
    program = file.with_suffix('.exe')
    subprocess.run([str(compiler), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                    '-fsanitize-trap=all', str(file), '-o', str(program)], env=env, check=True)
    subprocess.run([str(program)], env=env, check=True)

receipt = {'order_cases': 7, 'effective_attachment_shape_cases': 9, 'status': 'pass',
           'sources': {name: hashlib.sha256((lane / name).read_bytes()).hexdigest() for name in
                       ('resource_command_effects.c', 'resource_core_registry.c', 'vk_exec.c')}}
(here / 'ordered-attachment.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
