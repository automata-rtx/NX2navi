from pathlib import Path
from difflib import unified_diff
base=Path('build/private-ubo-fragments')
test=Path('tests/inline_uniform_backing_check.py')
old=test.read_text()
changed=old
def replace(a,b):
    global changed
    assert changed.count(a)==1,a
    changed=changed.replace(a,b)
replace('uint8_t data[32];','uint8_t data[64];')
replace('assert(!clamp&&!*out&&n&&n<=32);','assert(!clamp&&!*out&&n&&n<=65536);')
replace('static RcRegistry *r;','''typedef struct {
    uint64_t offset, bytes;
    const void *data;
    RcRegistryPosition output;
} VkExecUniformUpdateFragment;
static RcRegistry *r;''')
replace('int main(void){','''static RcRegistryWrite record_update(VkExec *ex,const p_update_ub *command){
    VkExecUpdateDestination target={0};
    OK(vk_mem_span_native_input(command->dst,command->size,0,&target.span,&target.hold));
    target.count=vk_mem_span_input_intervals(target.hold,command->dst,command->size,&target.writes);
    assert(target.count==1&&target.writes);
    RcRegistryWrite actual=declare(target.writes[0].range,ex->resource_op*2+1);
    upd_note(ex,command,target.span,&target);
    vk_mem_span_capture_release(&target.hold);
    return actual;
}
static void partial_updates(void){
    const uint64_t base=0x1000,bytes=65536;
    VkExec ex={1,376};
    r=rc_registry_create((RcRegistryConfig){16,16,2});assert(r);
    upd_begin(&ex);OK(rc_registry_produced_scene_begin(r,1));UPD.watched=1;
    const p_update_ub earlier={.dst=base+0x20,.size=0x40};
    RcRegistryWrite first=record_update(&ex,&earlier);
    ex.resource_op=380;position=(RcRegistryPosition){1,760};
    OK(rc_registry_declare_through(r,(RcRegistryPosition){1,760}));
    VkMemSpan span={0};
    VkMemSpanCapture *hold=NULL;
    OK(vk_mem_span_native_input(base,bytes,0,&span,&hold));
    VkExecUniformUpdateFragment fragments[4];
    uint32_t count=UINT32_MAX;
    assert(vk_exec_uniform_update_native(&ex,base,bytes,&span,hold)==VK_EXEC_UNIFORM_UPDATE_STALE);
    OK(vk_exec_uniform_update_fragments(&ex,base,bytes,&span,hold,position,fragments,4,&count));
    assert(count==1&&fragments[0].offset==0x20&&fragments[0].bytes==0x40&&fragments[0].data==earlier.data&&
        fragments[0].output.scene==1&&fragments[0].output.ordinal==753);
    assert(vk_exec_uniform_update_fragments(&ex,base,bytes,&span,hold,position,NULL,0,&count)==RC_REGISTRY_CAPACITY&&!count);
    assert(vk_exec_uniform_update_fragments(&ex,base,bytes,&span,hold,(RcRegistryPosition){1,759},fragments,4,&count)==
        RC_REGISTRY_INVALID&&!count);

    ex.resource_op=381;
    const p_update_ub later={.dst=base+0x30,.size=0x10};
    RcRegistryWrite second=record_update(&ex,&later);
    RcRegistryWrite blocked=declare((RcSourceRange){4,200+0x24,2},765);
    RcRegistryWrite disjoint=declare((RcSourceRange){8,0,8},767);
    OK(rc_registry_declare_through(r,(RcRegistryPosition){1,770}));
    position.ordinal=764;
    OK(vk_exec_uniform_update_fragments(&ex,base,bytes,&span,hold,position,fragments,4,&count));
    assert(count==3&&fragments[0].offset==0x20&&fragments[0].bytes==0x10&&fragments[0].data==earlier.data&&
        fragments[1].offset==0x30&&fragments[1].bytes==0x10&&fragments[1].data==later.data&&
        fragments[2].offset==0x40&&fragments[2].bytes==0x20&&fragments[2].data==earlier.data+0x20);
    assert(vk_exec_uniform_update_fragments(&ex,base,bytes,&span,hold,position,fragments,2,&count)==RC_REGISTRY_CAPACITY&&!count);
    position.ordinal=768;
    assert(vk_exec_uniform_update_fragments(&ex,base,bytes,&span,hold,position,fragments,4,&count)==RC_REGISTRY_BLOCKED&&!count);
    OK(rc_registry_write_cancel(r,blocked));
    OK(rc_registry_handoff_through(r,(RcRegistryPosition){1,767}));
    OK(rc_registry_write_submit(r,first,1));OK(rc_registry_write_complete(r,first,1));
    OK(rc_registry_write_submit(r,second,1));OK(rc_registry_write_complete(r,second,1));
    OK(rc_registry_write_submit(r,disjoint,1));OK(rc_registry_write_complete(r,disjoint,1));
    OK(vk_exec_uniform_update_fragments(&ex,base,bytes,&span,hold,position,fragments,4,&count));
    assert(count==3&&fragments[1].data==later.data);
    incarnation++;
    assert(vk_exec_uniform_update_fragments(&ex,base,bytes,&span,hold,position,fragments,4,&count)==RC_REGISTRY_STALE&&!count);
    vk_mem_span_capture_release(&hold);
    const uint64_t old=backing;
    backing=91;
    OK(vk_mem_span_native_input(base,bytes,0,&span,&hold));
    OK(vk_exec_uniform_update_fragments(&ex,base,bytes,&span,hold,position,fragments,4,&count));
    assert(!count); // New actual backing at the same VA has no inline content to transplant.
    vk_mem_span_capture_release(&hold);
    backing=old;
    upd_end:
    vk_exec_draw_update_history_end(1);
    rc_registry_destroy(r);
}
int main(void){'''.replace('    upd_end:\n',''))
replace('    puts("inline uniform producer:', '    partial_updates();\n    puts("inline uniform producer:')
patch=''.join(unified_diff(old.splitlines(keepends=True),changed.splitlines(keepends=True),'a/'+test.as_posix(),'b/'+test.as_posix()))
(base/'tests.patch').write_bytes(patch.encode())
(base/'inline_uniform_backing_check.py').write_text(changed.replace("ROOT = Path(__file__).resolve().parents[1]", "ROOT = Path.cwd()"))
