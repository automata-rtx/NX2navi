from pathlib import Path
import difflib,subprocess
stage=Path('build/history-flat3d-provider')
inputs={}
outputs={}
def files(path):
    inputs[path]=Path(path).read_text()
    return inputs[path],(stage/path).read_text()
def section(source,start,end):
    at=source.index(start)
    return source[at:source.index(end,at+len(start))]
def replace_region(live,staged,start,end,staged_start=None,staged_end=None):
    return live.replace(section(live,start,end),section(staged,staged_start or start,staged_end or end),1)
path='runtime/vk_texture.c'
live,staged=files(path)
live=replace_region(live,staged,'static int flat3d_material_attach(','const VkTexImage *vk_texture_flat3d_locked(')
anchor='static const VkTexImage *texture_by_slot_locked(int id, view_t *view, int *has_view, VkTextureSampleStatus *status);'
assert live.count(anchor)==1
live=live.replace(anchor,section(staged,'struct VkTextureHistorical3D {',anchor)+anchor)
outputs[path]=live
path='runtime/vk_texture_registrations.h'
_,outputs[path]=files(path)
path='runtime/texture_resource.h'
live,staged=files(path)
typedef='typedef struct TextureImagePublication TextureImagePublication;\n'
assert live.count(typedef)==1
live=live.replace(typedef,'')
anchor='typedef struct {\n    const VkTexImage *image;'
assert live.count(anchor)==1
live=live.replace(anchor,section(staged,'typedef struct VkTextureHistorical3D',anchor)+anchor)
outputs[path]=live
path='runtime/vk_exec.c'
live,staged=files(path)
live=replace_region(live,staged,'VkExecRestoreResult vk_exec_prepare_texture_restore(','typedef struct {\n    const p_copy_b2t *operation;',
 'VkSyncProgressResult vk_exec_texture_capacity(')
outputs[path]=live
path='runtime/vk_exec.h'
live,staged=files(path)
anchor='    int (*current)(void *), void *context, const VkTexImage **image, VkResult *failure);\n'
assert live.count(anchor)==1
live=live.replace(anchor,anchor+section(staged,'VkSyncProgressResult vk_exec_texture_capacity(', '\nvoid vk_exec_required_graphics_unavailable')+'\n')
outputs[path]=live
path='runtime/vk_exec_draw.c'
live,staged=files(path)
live=replace_region(live,staged,'        if (demanded && (historical == VK_TEXTURE_REGISTRATION_GONE ||','        // A shader that reads this binding')
live=replace_region(live,staged,'        // Validate the descriptor identity installed for this history','        PoolMemberReceipt *receipt =')
live=replace_region(live,staged,'static int flat3d_stage(', '// The submitting thread retains this selection',
 'static int flat3d_history_changed(')
anchor='    if (!draw->feedback_selected) {'
assert live.count(anchor)==1
graphics_guard='    if (!ordered && vk_texture_registration_scope_token()) {\n        const GfxShader *shaders[] = {draw->state.vs, draw->state.fs, draw->state.ts};'
assert staged.count(graphics_guard)==1
live=live.replace(anchor,section(staged,graphics_guard,anchor)+anchor)
call='flat3d_stage(ex, flat_shaders[i], flat_stages[i], 0, &flat_needed)'
assert live.count(call)==1
live=live.replace(call,call.replace('0, &flat_needed','0, 0, &flat_needed'))
outputs[path]=live
for name in ('flat3d_lifetime_check.py','flat3d_preflight_check.py','resource_pool_receipts_check.py',
    'texture_descriptor_provenance_check.py','texture_registration_history_check.c'):
    path='tests/'+name
    _,outputs[path]=files(path)
path='tests/texture_resource_check.py'
inputs[path]=Path(path).read_text()
outputs[path]=inputs[path].replace('typedef uintptr_t VkCommandBuffer;','typedef uintptr_t VkCommandBuffer;\ntypedef int VkResult;')
patch=stage/'historical-flat3d.patch'
changes=''.join(''.join(difflib.unified_diff(inputs[path].splitlines(True),output.splitlines(True),
    fromfile='a/'+path,tofile='b/'+path)) for path,output in outputs.items())
patch.write_bytes(changes.encode())
subprocess.run(['git','apply','--check','--ignore-space-change',str(patch)],check=True)
subprocess.run(['git','apply','--ignore-space-change',str(patch)],check=True)
