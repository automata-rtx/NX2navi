from pathlib import Path
import difflib
import sys

work=Path(__file__).resolve().parent
root=work.parents[1]
path='tests/graphics_device_pointer_check.py'
source=(root/path).read_text(encoding='utf-8')
edit=source


def rewrite(old,new,count=1):
    global edit
    assert edit.count(old)==count,(edit.count(old),old[:90])
    edit=edit.replace(old,new)


rewrite('''phase = between(draw, "static VkExecGraphicsResult mfb_device_pointers_prepare(",
                "static VkExecGraphicsResult mfb_dependencies_ready(")''', '''phase = between(draw, "static int mfb_pointer_input_disjoint(", "static const GfxShaderRes *mfb_task_table_binding(") + between(
    draw, "static VkExecGraphicsResult mfb_device_pointers_prepare(", "static VkExecGraphicsResult mfb_dependencies_ready(")''')
rewrite('    int prepared;\n    EffectStorageCapture output;', '    int prepared,task_input;\n    EffectStorageCapture output;')
rewrite('''    VkMemSpanCapture *native;
} EffectStorageCapture;''', '''    VkMemSpanCapture *native;
    RcInterval *mapped;
    uint32_t mapped_count;
} EffectStorageCapture;''')
rewrite('''typedef struct {const GfxShader *shader;} MfbPhaseUse;
typedef struct { MfbPhaseUse task,mesh; const GfxShader *ts,*ms; unsigned selected_cb; } MfbDraw;''', '''typedef int VkPipeInfo;
typedef struct {const GfxShader *shader;const VkPipeInfo *info;} MfbPhaseUse;
typedef struct { MfbPhaseUse task,mesh; const GfxShader *ts,*ms; unsigned selected_cb; } MfbDraw;
typedef struct {uint64_t identity;int current;} VkTextureWriteTarget;
typedef struct {unsigned pin;} VkPinnedTextureWrite;
typedef struct {int written;VkTextureWriteTarget *write_target;VkPinnedTextureWrite pinned;} EffectImageCapture;
typedef struct {unsigned first,end;} StoragePhaseUse;
typedef struct {
    uint32_t count;StoragePhaseUse phases[2];
    struct {EffectImageCapture *images;} bindings;
} VkExecStoragePhase;
static int vk_texture_write_disjoint_input(const VkTextureWriteTarget *target,const VkPinnedTextureWrite *pin,
    const RcInterval *input,uint32_t count) {
    if (!target||pin||!target->current||!input||!count) return 0;
    for (uint32_t i=0;i<count;i++) if (input[i].mapping==target->identity) return 0;
    return 1;
}''')
rewrite('''    MfbDraw *fallback;
    const GfxShader *pointer_shaders[8];''', '''    MfbDraw *fallback;
    VkExecStoragePhase *storage;
    const GfxShader *pointer_shaders[8];''')
rewrite('''    ex->cb=48;return VK_EXEC_GRAPHICS_READY;''', '''    static RcInterval selected_target[2]={{0x4400},{0x4800}};
    for (unsigned i=0;i<2;i++) {
        draw->pointer_sources[i].value=selected_target[i].mapping;
        draw->pointer_sources[i].output.mapped=&selected_target[i];
        draw->pointer_sources[i].output.mapped_count=1;
        draw->pointer_sources[i].prepared=1;
    }
    ex->cb=48;return VK_EXEC_GRAPHICS_READY;''')
rewrite('''static int gfx_shader_write_inventory_complete(const GfxShader *s){return s->complete;}
__MFB_POINTER_PHASE__''', '''static int mfb_selected_compute_writes_known(const MfbPhaseUse *phase,const EffectStorageCapture *external){
    return !external&&phase->shader->complete;
}
static int mfb_phase_guest_writes_known(const GfxShader *shader,const VkPipeInfo *info,
    const VkExecStoragePhase *storage,uint32_t phase){
    (void)info;return shader->complete&&(!shader->writes||(storage&&phase<storage->count));
}
static unsigned phase_refusals;
static VkExecGraphicsResult mfb_storage_phase_ready(VkExec *ex,VkExecGraphicsDraw *draw,int early_final){
    assert(ex&&draw&&!early_final);return VK_EXEC_GRAPHICS_READY;
}
static VkExecGraphicsResult mfb_task_pointer_prepare(VkExec *ex,VkExecGraphicsDraw *draw,int early_final){
    assert(ex&&draw&&draw->pointer_count==2&&!early_final);
    phase_refusals++;return VK_EXEC_GRAPHICS_UNAVAILABLE;
}
__MFB_POINTER_PHASE__''')
rewrite('''    MfbDraw phases={.task={&task},.mesh={&mesh},.ts=&task,.ms=&mesh};''',
        '''    MfbDraw phases={.task={.shader=&task},.mesh={.shader=&mesh},.ts=&task,.ms=&mesh};''')
rewrite('''    assert(draw.pointer_count==1 && phases.selected_cb==10 && !copies);
    release(&draw.pointer_sources,&draw.pointer_count);
    task.writes=0;task.complete=0;''', '''    assert(draw.pointer_count==2 && phases.selected_cb==10 && !copies && phase_refusals==1);
    release(&draw.pointer_sources,&draw.pointer_count);
    VkTextureWriteTarget produced={.identity=0x9999,.current=1};
    EffectImageCapture captured={.written=1,.write_target=&produced};
    VkExecStoragePhase proof={.count=1,.phases={{0,1}},.bindings={&captured}};
    draw.storage=&proof;
    assert(mfb_device_pointers_prepare(&ex,&draw,0)==VK_EXEC_GRAPHICS_READY&&phases.selected_cb==48);
    release(&draw.pointer_sources,&draw.pointer_count);
    produced.identity=ex.ssbo[NVN_STAGE_MESH][3].addr;
    assert(mfb_device_pointers_prepare(&ex,&draw,0)==VK_EXEC_GRAPHICS_UNAVAILABLE&&phase_refusals==2);
    release(&draw.pointer_sources,&draw.pointer_count);
    produced.identity=0x4800;
    assert(mfb_device_pointers_prepare(&ex,&draw,0)==VK_EXEC_GRAPHICS_UNAVAILABLE&&phase_refusals==2);
    release(&draw.pointer_sources,&draw.pointer_count);
    produced.identity=0x9999;produced.current=0;
    assert(mfb_device_pointers_prepare(&ex,&draw,0)==VK_EXEC_GRAPHICS_UNAVAILABLE&&phase_refusals==3);
    release(&draw.pointer_sources,&draw.pointer_count);
    draw.storage=NULL;
    task.writes=0;task.complete=0;''')
rewrite('''    assert(draw.pointer_count==1&& !copies);''', '''    assert(draw.pointer_count==2&&!copies&&phase_refusals==4);''')
rewrite('''selected stages, before-effects batch, unknown/producing predecessor refusal''',
        '''selected stages, before-effects batch, disjoint exact outputs, overlap and unknown refusal''')

out=work/'phase-check'/path
out.parent.mkdir(exist_ok=True,parents=True)
out.write_text(edit,encoding='utf-8',newline='\n')
(work/'phase-check.patch').write_text(''.join(difflib.unified_diff(source.splitlines(keepends=True),
    edit.splitlines(keepends=True),'a/'+path,'b/'+path)),encoding='utf-8',newline='\n')

if '--check' in sys.argv:
    for field,name,parent in (('draw','vk_exec_draw.c','phase-draw'),('replay','vk_exec.c','phase-read'),
                              ('header','vk_exec.h','phase-read')):
        original=f'{field} = (root / "runtime/{name}").read_text()'
        new=f'{field} = Path({str(work/parent/"runtime"/name)!r}).read_text()'
        assert edit.count(original)==1
        edit=edit.replace(original,new,1)
    exec(compile(edit,str(root/path),'exec'),{'__file__':str(root/path),'__name__':'__main__'})
