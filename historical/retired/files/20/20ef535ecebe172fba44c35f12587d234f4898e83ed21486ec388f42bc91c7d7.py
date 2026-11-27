from pathlib import Path
import difflib
import sys

work=Path(__file__).resolve().parent
root=work.parents[1]
name='tests/device_pointer_readback_check.py'
path=root/name
base=path.read_text(encoding='utf-8')
text=base


def edit(old,new):
    global text
    assert text.count(old)==1,(text.count(old),old[:90])
    text=text.replace(old,new,1)


edit("end = text.index('VkMemMirrorInputPolicy vk_exec_mirror_input_policy(', start)",
     """end = text.index('VkMemMirrorInputPolicy vk_exec_mirror_input_policy(', start)
phase_start = text.index('VkResult vk_exec_pointer_phase_prepare(')
phase_end = text.index('void vk_exec_resource_handoff(', phase_start)""")
edit('enum {PW_OP};', '''enum {PW_OP, PW_SPLIT};
static int part_start;
static unsigned phase_notes, phase_queries, adopted;
static RcRegistryBufferPhaseOutcome phase_outcome;
static const RcRegistryBufferPhaseExtent task={.writer={9,1},.interval={UINT64_C(0x8000004000),2,{91,16,8}}};''')
edit('static void group_drain(VkExec *ex,int why){assert(ex==x_cur&&why==PW_OP);groups++;}',
     'static void group_drain(VkExec *ex,int why){assert(ex==x_cur&&(why==PW_OP||why==PW_SPLIT));groups++;}')
anchor='VkResult vmaInvalidateAllocation(VmaAllocator allocator,VmaAllocation allocation,VkDeviceSize start,VkDeviceSize size){'
edit(anchor,'''VkSyncProgressResult vk_sync_progress_split_before(VkExec *ex,VkCommandBuffer *tail,uint64_t ordinal){
    assert(ex==x_cur&&ordinal==position.ordinal&&copies==1&&barriers==2&&ex->recorded==2&&pending.arg);
    if(completion==VK_SYNC_PROGRESS_COMPLETE)mapped_value=sample;
    if(mutate_after_cut)coherent=0;
    if(completion==VK_SYNC_PROGRESS_COMPLETE||completion==VK_SYNC_PROGRESS_STOPPED_AFTER_CUT)
        *tail=(VkCommandBuffer)(uintptr_t)81;
    return completion;
}
static void progress_adopt_tail(VkExec *ex,VkCommandBuffer cb){
    assert(ex==x_cur&&cb==(VkCommandBuffer)(uintptr_t)81&&!adopted);ex->cb=cb;adopted++;
}
RcRegistryResult rc_registry_buffer_phase_note(RcRegistry *r,const RcRegistryBufferPhaseExtent *receipt,
    uint32_t count,RcRegistryPosition read,RcRegistryBufferPhaseOutcome outcome){
    assert(r==rc_registry_runtime()&&receipt==&task&&count==1&&read.ordinal==position.ordinal&&adopted==1&&!phase_notes);
    phase_notes++;phase_outcome=outcome;return RC_REGISTRY_OK;
}
RcRegistryResult rc_registry_read_device_buffer_phase(RcRegistry *r,const RcInterval *input,uint32_t input_count,
    const RcRegistryBufferPhaseExtent *receipt,uint32_t count,RcRegistryPosition read){
    assert(r==rc_registry_runtime()&&input==&range&&input_count==1&&receipt==&task&&count==1&&
           read.ordinal==position.ordinal&&phase_notes==1&&phase_outcome==RC_REGISTRY_BUFFER_PHASE_COMPLETED);
    phase_queries++;return RC_REGISTRY_OK;
}
'''+anchor)
edit('    mapped_value=0;completion=VK_SYNC_PROGRESS_COMPLETE;',
     '    phase_notes=phase_queries=adopted=part_start=0;\n    mapped_value=0;completion=VK_SYNC_PROGRESS_COMPLETE;')
edit('static int recording, coherent, proof_open, stopped, restore_stage, mutate_after_cut;',
     '''static int recording, coherent, proof_open, stopped, restore_stage, mutate_after_cut;
void rt_fatal(const char *format, ...) { fputs(format, stderr); abort(); }''')

edit('''int main(void){
    uint64_t value=7;''','''static void actual_task_read(void){
    const VkMemSpan span={.buffer=source_buffer,.alloc=device_allocation,.offset=16,.avail=8,.cls=VK_MCLS_DEVICE};
    for(unsigned test=0;test<4;test++){
        reset();execution.in_pass=0;execution.resource_next=execution.resource_op;
        VkExecPointerReadback *staging=NULL;
        assert(vk_exec_pointer_phase_prepare(&staging)==VK_SUCCESS&&staging&&staging_allocs==1);
        uint64_t value=7;
        assert(vk_exec_read_device_pointer_phase(x_cur,&staging,&span,&capture,&range,1,&task,1,position,&value)==
               VK_SYNC_PROGRESS_UNAVAILABLE&&staging&&value==7&&!copies&&!phase_notes);
        execution.recorded=1;
        const VkSyncProgressResult expected[]={VK_SYNC_PROGRESS_COMPLETE,VK_SYNC_PROGRESS_STOPPED_AFTER_CUT,
                                               VK_SYNC_PROGRESS_UNAVAILABLE,VK_SYNC_PROGRESS_UNAVAILABLE};
        completion=test==1?VK_SYNC_PROGRESS_STOPPED_AFTER_CUT:test==2?VK_SYNC_PROGRESS_UNAVAILABLE:VK_SYNC_PROGRESS_COMPLETE;
        mutate_after_cut=test==3;
        assert(vk_exec_read_device_pointer_phase(x_cur,&staging,&span,&capture,&range,1,&task,1,position,&value)==expected[test]);
        assert(!staging&&copies==1&&barriers==2&&pending.arg&&adopted==(test!=2)&&phase_notes==(test!=2));
        assert(value==(test==0?sample:7)&&phase_queries==(test==0));
        if(test==0||test==3){
            assert(phase_outcome==RC_REGISTRY_BUFFER_PHASE_COMPLETED&&staging_releases==1&&invalidates==1);
            pending.done(pending.arg);
        }else{
            assert(!staging_releases&&!invalidates);
            if(test==1) assert(phase_outcome==RC_REGISTRY_BUFFER_PHASE_POSSIBLY_ISSUED);
            pending.cancel(pending.arg,test==1);
        }
        pending.arg=NULL;assert(staging_releases==1&&capture.refs==1);
    }
}
int main(void){
    actual_task_read();
    uint64_t value=7;''')
edit('source.write_text(FIXTURE+text[start:end]+CASES)',
     'source.write_text(FIXTURE+text[start:end]+text[phase_start:phase_end]+CASES)')
edit('device storage pointer: required stage admission, exact native copy/fence, remap and safe cancellation passed',
     'device storage pointer: exact local task completion and tail, ordinary native copy, remap and cancellation passed')

(work/'phase-copy-check.patch').write_text(''.join(difflib.unified_diff(base.splitlines(keepends=True),
    text.splitlines(keepends=True),'a/'+name,'b/'+name)),encoding='utf-8',newline='\n')
if '--check' in sys.argv:
    sys.argv=[str(path)]
    exec(compile(text,str(path),'exec'),{'__file__':str(path),'__name__':'__main__'})
