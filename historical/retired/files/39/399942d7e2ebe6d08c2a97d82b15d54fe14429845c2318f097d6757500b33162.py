from pathlib import Path
import difflib

work = Path(__file__).resolve().parent
root = work.parents[1]
out = work / 'phase-probe'
shaders = root/'runtime/shaders'

task = (shaders/'meshfb_probe_t.task').read_text(encoding='utf-8')
task = task.replace('layout(set = 0, binding = 1) uniform Params { uvec4 shift; } u;',
                    'layout(set = 0, binding = 1) uniform Params { uvec4 shift; } u;\n'
                    'layout(set = 0, binding = 2, std430) writeonly buffer PointerTable { uvec2 address; } table;')
anchor = '    uint count = (t * 3u + u.shift.x) % 5u;'
assert anchor in task and 'PointerTable' in task
task = task.replace(anchor, anchor+'\n    if (tid == 0u && t == 0u) table.address = u.shift.yz;', 1)

mesh = (shaders/'meshfb_probe_tm.mesh').read_text(encoding='utf-8')
anchor = 'shared uint mem[612];'
assert anchor in mesh
mesh = mesh.replace(anchor, 'layout(set = 0, binding = 2, std430) readonly buffer SelectedColor { uint rgba; } color;\n'+anchor,1)
start = mesh.index('        vec4 c = mine ?')
end = mesh.index('\n',start)
mesh = mesh[:start]+'        vec4 c = mine ? unpackUnorm4x8(color.rgba) : vec4(1.0, 0.0, 1.0, 1.0);'+mesh[end:]

runtime = out/'runtime'
(runtime/'shaders').mkdir(exist_ok=True,parents=True)
(runtime/'shaders/meshfb_task_pointer_probe_task.task').write_text(task,encoding='utf-8',newline='\n')
(runtime/'shaders/meshfb_task_pointer_probe_mesh.mesh').write_text(mesh,encoding='utf-8',newline='\n')

path = 'runtime/mesh_fb_probe.c'
base = (root/path).read_text(encoding='utf-8')
src = base


def edit(old,new):
    global src
    assert src.count(old)==1,(src.count(old),old[:100])
    src=src.replace(old,new,1)


edit('#include "meshfb_storage_probe_tm_spv.h"', '#include "meshfb_storage_probe_tm_spv.h"\n'
    '#include "meshfb_task_pointer_probe_task_spv.h"\n#include "meshfb_task_pointer_probe_mesh_spv.h"')
edit('typedef struct { uint64_t task, mesh, final; int skip_final; } MeshStorageProbe;', '''typedef struct {
    uint64_t table, selected, verify;
    p_copy_b2b seed[3];
} MeshPointerProbe;
typedef struct {
    uint64_t task, mesh, final;
    int skip_final;
    const MeshPointerProbe *pointer;
} MeshStorageProbe;''')
edit('uint32_t vk_exec_probe_mfb_storage_canceled(void);', 'uint32_t vk_exec_probe_mfb_storage_canceled(void);\n'
    'uint32_t vk_exec_probe_mfb_pointer_phases(void);')
edit('''    uint8_t *q = put(stream, OP_BEGIN, NULL, 0);
    p_set_rt rt;''', '''    uint8_t *q = put(stream, OP_BEGIN, NULL, 0);
    const MeshPointerProbe *pointer = storage ? storage->pointer : NULL;
    if (pointer) for (unsigned i=0;i<3;++i) q=put(q,OP_COPY_B2B,&pointer->seed[i],sizeof pointer->seed[i]);
    p_set_rt rt;''')
edit('''        memcpy(mu, d[i].tint, 16), memcpy(mu + 16, grid, 16), memcpy(tu, shift, 16);''', '''        if (pointer) {
            shift[1]=(uint32_t)pointer->selected;
            shift[2]=(uint32_t)(pointer->selected>>32);
        }
        memcpy(mu, d[i].tint, 16), memcpy(mu + 16, grid, 16), memcpy(tu, shift, 16);
        if (pointer) {
            b->guest_written((uintptr_t)mu,32);
            b->guest_written((uintptr_t)tu,16);
        }''')
edit('''        if (storage) {
            const p_bind_handles task_image''', '''        if (pointer) {
            const p_bind_buf writer={6,1,pointer->table,16}; // NVN task stage
            const p_bind_buf reader={7,1,pointer->table,16}; // NVN mesh stage
            q=put(q,OP_BIND_SSBO,&writer,sizeof writer);
            q=put(q,OP_BIND_SSBO,&reader,sizeof reader);
        } else if (storage) {
            const p_bind_handles task_image''')
edit('''    q = put(q, OP_END, NULL, 0);
    CHECK(q <= stream + sizeof stream''', '''    if (pointer) {
        const p_copy_b2b verify={pointer->table,pointer->verify,8};
        q=put(q,OP_COPY_B2B,&verify,sizeof verify);
    }
    q = put(q, OP_END, NULL, 0);
    CHECK(q <= stream + sizeof stream''')
anchor = 'static int draw_part(const GfxBackend *b, uint8_t *guest) {\n'
edit(anchor, (work/'task-pointer-probe.c').read_text(encoding='utf-8')+'\n'+anchor)
edit('''    if (storage_only) {
        int saved = c->mesh_fallback;''', '''    if (storage_only || rt_knob("PROBE_MFB_TASK_POINTER", "0") == 1) {
        int saved = c->mesh_fallback;''')
edit('''        int failed = storage_draw_part(b, &pool, &color);''', '''        int failed = storage_only ? storage_draw_part(b, &pool, &color) : task_pointer_draw_part(b, guest, &pool, &color);''')
(out/path).write_text(src,encoding='utf-8',newline='\n')
(work/'phase-probe.patch').write_text(''.join(difflib.unified_diff(base.splitlines(keepends=True),src.splitlines(keepends=True),
    'a/'+path,'b/'+path)),encoding='utf-8',newline='\n')
