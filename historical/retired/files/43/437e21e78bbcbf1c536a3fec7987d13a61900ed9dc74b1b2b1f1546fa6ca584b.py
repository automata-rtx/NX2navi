from pathlib import Path
from difflib import unified_diff

path=Path('tests/device_pointer_readback_check.py')
test=path.read_text()
result=test
def swap(a,b):
    global result
    assert result.count(a)==1,a
    result=result.replace(a,b)

swap("""parser.add_argument('--source', type=Path, default=ROOT/'runtime/vk_exec.c')
args = parser.parse_args()
text = args.source.read_text()""", """parser.add_argument('--source', type=Path, default=ROOT/'runtime/vk_exec.c')
parser.add_argument('--runtime', type=Path, default=ROOT/'runtime')
args = parser.parse_args()
text = args.source.read_text()
pass_struct = text[text.index('struct VkExecGraphicsPass {'):text.index('static int graphics_pass_hooks_active(')]
pass_start = text.index('int vk_exec_graphics_pass_current(')
pass_end = text.index('\\n}', pass_start)+len('\\n}')
""")
swap("""phase_start = text.index('VkResult vk_exec_pointer_phase_prepare(')""","""phase_start = text.index('VkResult vk_exec_pointer_phase_prepare(')""")
swap("""static unsigned phase_notes, phase_queries, adopted;""", """static unsigned phase_notes, phase_queries, adopted;
enum PassChange { SAME_PASS, RT_CHANGED, LOAN_REPLACED, SERIAL_CHANGED, HOOK_STARTED, ONLY_EXTENT_CHANGED };
static enum PassChange change_after_cut;
static int loan_current, hooks;
static uint32_t noatt_width;
static VkTextureTargetLoan *const target_loan=(VkTextureTargetLoan *)(uintptr_t)51;
static int graphics_pass_hooks_active(void){return hooks;}
int vk_texture_target_loan_current(const VkTextureTargetLoan *loan){assert(loan==target_loan);return loan_current;}
int vk_texture_target_loan_private(const VkTextureTargetLoan *loan){assert(loan==target_loan);return 0;}
void vk_exec_noatt_dims(const VkExec *ex,uint32_t *w,uint32_t *h){assert(ex==x_cur);*w=noatt_width;*h=16;}
""")
swap("""    if(mutate_after_cut)coherent=0;
    if(completion==VK_SYNC_PROGRESS_COMPLETE||completion==VK_SYNC_PROGRESS_STOPPED_AFTER_CUT)""","""    if(mutate_after_cut)coherent=0;
    switch(change_after_cut){
    case SAME_PASS: break;
    case RT_CHANGED: ex->rt.color[0]=(const tex_t *)(uintptr_t)73; break;
    case LOAN_REPLACED: loan_current=0; break;
    case SERIAL_CHANGED: ex->pass_serial++; break;
    case HOOK_STARTED: hooks=1; break;
    case ONLY_EXTENT_CHANGED: noatt_width++; break;
    }
    if(completion==VK_SYNC_PROGRESS_COMPLETE||completion==VK_SYNC_PROGRESS_STOPPED_AFTER_CUT)""")
swap("""    phase_notes=phase_queries=adopted=part_start=0;
    mapped_value=0;completion=VK_SYNC_PROGRESS_COMPLETE;""","""    phase_notes=phase_queries=adopted=part_start=hooks=0;
    change_after_cut=SAME_PASS; loan_current=1;noatt_width=16;
    mapped_value=0;completion=VK_SYNC_PROGRESS_COMPLETE;""")
swap("""    for(unsigned test=0;test<4;test++){
        reset();execution.in_pass=0;execution.resource_next=execution.resource_op;
        VkExecPointerReadback *staging=NULL;""","""    for(unsigned test=0;test<9;test++){
        reset();execution.in_pass=0;execution.resource_next=execution.resource_op;
        execution.pass_serial=31;
        const VkCommandBuffer prefix=execution.cb;
        VkExecGraphicsPass captured={.fence=execution.fence,.barrier_cb=prefix,.barrier_pass=31,
            .barrier_was_open=1,.shape={.pass_noatt=1,.pass_w=16,.pass_h=16},
            .bindings={{.binding={.image=255}}},.loan={target_loan}};
        const VkExecGraphicsPass original=captured;
        assert(vk_exec_graphics_pass_current(x_cur,&captured));
        VkExecPointerReadback *staging=NULL;""")
swap("""        assert(vk_exec_read_device_pointer_phase(x_cur,&staging,&span,&capture,&range,1,&task,1,position,&value)==
               VK_SYNC_PROGRESS_UNAVAILABLE&&staging&&value==7&&!copies&&!phase_notes);""","""        assert(vk_exec_read_device_pointer_phase(x_cur,&staging,&span,&capture,&range,1,&task,1,position,&value,&captured)==
               VK_SYNC_PROGRESS_UNAVAILABLE&&staging&&value==7&&!copies&&!phase_notes);
        assert(captured.barrier_cb==prefix&&vk_exec_graphics_pass_current(x_cur,&captured));""")
swap("""        const VkSyncProgressResult expected[]={VK_SYNC_PROGRESS_COMPLETE,VK_SYNC_PROGRESS_STOPPED_AFTER_CUT,
                                               VK_SYNC_PROGRESS_UNAVAILABLE,VK_SYNC_PROGRESS_UNAVAILABLE};
        completion=test==1?VK_SYNC_PROGRESS_STOPPED_AFTER_CUT:test==2?VK_SYNC_PROGRESS_UNAVAILABLE:VK_SYNC_PROGRESS_COMPLETE;
        mutate_after_cut=test==3;
        assert(vk_exec_read_device_pointer_phase(x_cur,&staging,&span,&capture,&range,1,&task,1,position,&value)==expected[test]);
        assert(!staging&&copies==1&&barriers==2&&pending.arg&&adopted==(test!=2)&&phase_notes==(test!=2));
        assert(value==(test==0?sample:7)&&phase_queries==(test==0));
        if(test==0||test==3){
""", """        execution.cb=(VkCommandBuffer)(uintptr_t)72;
        assert(vk_exec_read_device_pointer_phase(x_cur,&staging,&span,&capture,&range,1,&task,1,position,&value,&captured)==
               VK_SYNC_PROGRESS_UNAVAILABLE&&staging&&value==7&&!copies&&!phase_notes);
        execution.cb=prefix;
        completion=test==1?VK_SYNC_PROGRESS_STOPPED_AFTER_CUT:test==2?VK_SYNC_PROGRESS_UNAVAILABLE:VK_SYNC_PROGRESS_COMPLETE;
        mutate_after_cut=test==3;
        if(test>=4)change_after_cut=(enum PassChange)(test-3);
        VkSyncProgressResult expected=test>=3?VK_SYNC_PROGRESS_UNAVAILABLE:completion;
        assert(vk_exec_read_device_pointer_phase(x_cur,&staging,&span,&capture,&range,1,&task,1,position,&value,&captured)==expected);
        assert(!staging&&copies==1&&barriers==2&&pending.arg&&adopted==(test!=2)&&phase_notes==(test!=2));
        assert(value==(test==0?sample:7)&&phase_queries==(test==0||test>=4));
        assert(captured.barrier_cb==(test==0?execution.cb:prefix));
        assert(!captured.activated&&!memcmp(&captured.shape,&original.shape,sizeof captured.shape)&&
               !memcmp(captured.loan,original.loan,sizeof captured.loan)&&
               !memcmp(captured.bindings,original.bindings,sizeof captured.bindings));
        if(test==0){
            assert(vk_exec_graphics_pass_current(x_cur,&captured));
            assert(!vk_exec_graphics_pass_current(x_cur,&original));
        }
        if(test==0||test>=3){
""")
swap("""    source.write_text(FIXTURE+text[start:end]+text[phase_start:phase_end]+CASES)
    include=ROOT/'runtime'""", """    extra = text[text.index('static int graphics_pass_adopt_task_tail('):phase_end]
    if args.source.name != 'vk_exec.c':
        raise ValueError('expected runtime/vk_exec.c')
    source.write_text(FIXTURE+pass_struct+text[pass_start:pass_end]+text[start:end]+text[phase_start:text.index('static int graphics_pass_adopt_task_tail(')]+extra+CASES)
    include=ROOT/'runtime'""")
swap("""                   '-I'+str(include),'-I'+str(cc.parent.parent/'include/vma'),str(source),'-o',str(exe)],env=env,check=True)""", """                   '-I'+str(args.runtime),'-I'+str(include),'-I'+str(cc.parent.parent/'include/vma'),str(source),'-o',str(exe)],env=env,check=True)""")
swap("""    extra = text[text.index('static int graphics_pass_adopt_task_tail('):phase_end]
    if args.source.name != 'vk_exec.c':
        raise ValueError('expected runtime/vk_exec.c')
    source.write_text(FIXTURE+pass_struct+text[pass_start:pass_end]+text[start:end]+text[phase_start:text.index('static int graphics_pass_adopt_task_tail(')]+extra+CASES)""", """    source.write_text(FIXTURE+pass_struct+text[pass_start:pass_end]+text[start:end]+text[phase_start:phase_end]+CASES)""")
stage=Path('build/private-mfb-disjoint/pass-tail')
patch=''.join(unified_diff(test.splitlines(keepends=True),result.splitlines(keepends=True),'a/'+path.as_posix(),'b/'+path.as_posix()))
(stage/'tests.patch').write_bytes(patch.encode())
(stage/'device_pointer_readback_check.py').write_text(result.replace("ROOT = Path(__file__).resolve().parents[1]", "ROOT = Path.cwd()"))
