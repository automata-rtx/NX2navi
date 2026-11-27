from pathlib import Path
from difflib import unified_diff
stage=Path('build/private-buffer-producer')
patch=[]
def gather(name, edits, output = None):
    p=Path('tests')/name
    old=p.read_text()
    new=old
    for a,b in edits:
        assert new.count(a)==1,(name,a)
        new=new.replace(a,b,1)
    patch.extend(unified_diff(old.splitlines(keepends=True),new.splitlines(keepends=True),
        'a/'+p.as_posix(),'b/'+p.as_posix()))
    if output:
        (stage/name).write_text(output(new))

gather('resource_core_check.py', [('"gpu_capture", "native_image", "buffer_phase")',
                                   '"gpu_capture", "native_image", "buffer_phase", "buffer_producer")')])
fixture=(stage/'edit/tests/resource_core_buffer_producer_check.c').read_text()
patch.extend(unified_diff([],fixture.splitlines(keepends=True),'/dev/null','b/tests/resource_core_buffer_producer_check.c'))

gather('ordered_buffer_transfer_check.py', [
    ('''struct ResourceCommandEffects { unsigned count, raw, prepared, commits; RcInterval parts[8]; };''',
     '''struct ResourceCommandEffects { unsigned count, raw, prepared, commits, native; RcInterval parts[8]; };'''),
    ('''static int vk_mem_span_input_cpu_visible''',
     '''static int vk_mem_span_buffer_location(const VkMemSpanCapture *capture, const VkMemSpan *span,
                                         RcRegistryBufferLocation *value) {
    assert(capture->recorded && vk_mem_span_capture_current(capture, span));
    *value=(RcRegistryBufferLocation){span->buffer, capture->window->mirror, span->offset};
    return 1;
}
void resource_effects_buffer_prepare_native(const RcInterval *intervals, uint32_t count, uint64_t address,
                                           RcRegistryBufferLocation value) {
    Window *w=lookup(address);
    assert(count==1&&intervals->address==address&&intervals->mapping==w->mapping);
    assert(value.allocation==w->buffer&&value.incarnation==(uint64_t)w->mirror&&value.offset==address-w->addr);
    assert(!emitted&&!batches);
    effects.native++;
}
static int vk_mem_span_input_cpu_visible'''),
    ('''assert(barrier_calls==1&&pass_ends==1&&native_lookups==2&&warnings==1&&!failures&&effects.commits==1);''',
     '''assert(barrier_calls==1&&pass_ends==1&&native_lookups==2&&warnings==1&&!failures&&effects.commits==1&&effects.native==3);'''),
    ('''assert(emitted==3&&emitted_size==12&&pending==2&&batches==2&&completion_count==2&&!failures);''',
     '''assert(emitted==3&&emitted_size==12&&pending==2&&batches==2&&completion_count==2&&!failures&&effects.native==2);''')
], lambda s:s.replace("ROOT = Path(__file__).resolve().parents[1]", "ROOT = Path.cwd()").replace('str(args.runtime),','str(args.runtime), "-I" + str(ROOT / "runtime"),'))
cases=r'''static void native_buffer_output_fate(void) {
 const RcRegistryPosition output={1,5},read={1,6};
 const RcRegistryBufferSpan write={{0x9014,14,{42,100,24}},{30,1,208}};
 RcRegistryBufferSpan selected={{0xa000,15,{42,96,32}},{30,1,204}};
 for (int action=0;action<4;action++) {
  registry=rc_registry_create((RcRegistryConfig){8,12,3});assert(registry);
  RcRegistryGpuCapture base={0};
  assert(rc_registry_gpu_capture_begin(registry,&selected.interval.range,1,&base)==RC_REGISTRY_OK);
  ResourceCommandEffects *e=command(output.scene,output.ordinal);
  assert(resource_effects_add_intervals(e,&write.interval,1,&write.interval,1,RC_REGISTRY_BUFFER)==RC_REGISTRY_OK);
  seal(output.scene,read.ordinal);
  ResourceCommandEffects *prior=resource_effects_enter(e);
  assert(resource_effects_buffer_prepare_intervals(&write.interval,1,1));
  resource_effects_buffer_prepare_native(&write.interval,1,write.interval.address,write.native);
  RcRegistryBufferFragment f;
  uint32_t count;
  assert(rc_registry_gpu_capture_buffer_fragments(registry,base,&selected,1,read,&f,1,&count)==RC_REGISTRY_BLOCKED&&!count);
  if (action!=3) {
   resource_effects_buffers_commit(); /* analogous to actual VK copy/fill emitted immediately before */
   assert(rc_registry_gpu_capture_buffer_fragments(registry,base,&selected,1,read,&f,1,&count)==RC_REGISTRY_OK&&count==1);
   assert(f.interval.address==0xa004&&f.interval.mapping==15&&f.interval.range.size==24&&f.output.ordinal==5);
  }
  resource_effects_leave(prior);
  resource_effects_release(e);
  assert(nq==(unsigned)(action!=3));
  if (action==0) {
   handoff(output.scene,output.ordinal);q[0].done(q[0].arg);
  } else if (action==1) q[0].cancel(q[0].arg,0);
  else if (action==2) q[0].cancel(q[0].arg,1);
  nq=0;
  assert(rc_registry_gpu_capture_buffer_fragments(registry,base,&selected,1,read,&f,1,&count)==
    (action==2?RC_REGISTRY_BLOCKED:RC_REGISTRY_OK));
  assert(count==(unsigned)(action==0));
  assert(rc_registry_gpu_capture_end(registry,&base)==RC_REGISTRY_OK);
  rc_registry_destroy(registry);
 }
}
'''
def private(s):
    s=s.replace("ROOT=Path(__file__).resolve().parents[1]", "ROOT=Path.cwd(); OVERLAY=ROOT/'build/private-buffer-producer/edit/runtime'")
    s=s.replace("ROOT/'runtime/resource_command_effects.c'","OVERLAY/'resource_command_effects.c'")
    s=s.replace("ROOT/'runtime/resource_core_registry.c'","OVERLAY/'resource_core_registry.c'")
    s=s.replace("'-I',str(ROOT/'runtime')","'-I',str(OVERLAY),'-I',str(ROOT/'runtime')")
    s=s.replace('#include "resource_command_effects.h"','#include "resource_core_registry.h"\n#include "resource_command_effects.h"',1)
    return s
gather('resource_command_effects_check.py',(
    ('static void sampled_input_before_gpa(void){',cases+'static void sampled_input_before_gpa(void){'),
    (' bound_whole_image_fate();',' bound_whole_image_fate();\n native_buffer_output_fate();')), private)
(stage/'tests.patch').write_bytes(''.join(patch).encode())
