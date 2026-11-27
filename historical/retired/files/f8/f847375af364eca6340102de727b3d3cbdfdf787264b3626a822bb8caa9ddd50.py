from difflib import unified_diff
from pathlib import Path
stage = Path('build/private-native-mesh-marker')
path = Path('tests/resource_pipeline_progress_check.py')
original = path.read_bytes().decode()
s = original.replace('\r\n','\n')
changes = [
('''typedef struct { unsigned tag; const void *vs; } VkPipeState;''',
 '''typedef struct { unsigned tag; const void *vs; uint8_t native_mesh_rmw_marker; } VkPipeState;'''),
('''static void keys_note(const VkPipeState *s) { (void)s; abort(); }''',
 '''static void keys_note(const VkPipeState *s) { assert(s->native_mesh_rmw_marker); }'''),

('''typedef struct { VkPipeline pipeline; } VkPipeInfo;''','''typedef struct {
    VkPipeline pipeline;
    RcNativeRmwWord native_mesh_rmw;
    uint32_t native_mesh_rmw_binding;
} VkPipeInfo;'''),
('''#include "resource_core_budget.h"''','''#include "resource_core_budget.h"
#include "rc_native_rmw_word.h"'''),
('''static VkPipeline create_graphics_admitted(const VkPipeState *s, const GKey *k, const Layout *layout, uint32_t fs_off,
                                            VkResult *status) {''','''static VkPipeline create_graphics_admitted(const VkPipeState *s, const GKey *k, const Layout *layout, uint32_t fs_off,
                                            VkResult *status, uint32_t marker, RcNativeRmwWord *word) {'''),
('''    VkGraphicsPipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkPipeline out = VK_NULL_HANDLE;
    startup_compiler_calls++;
    *status = pipe_create_one(1, &ci, &out, VK_NULL_HANDLE);
    return out;''','''    assert(!marker || marker == 31);
    VkGraphicsPipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkPipeline out = VK_NULL_HANDLE;
    startup_compiler_calls++;
    *status = pipe_create_one(1, &ci, &out, VK_NULL_HANDLE);
    if (out && marker)
        *word = (RcNativeRmwWord){.atomic_word = 52141, .execution_model = 5365, .storage_binding = 5, .c0_byte = 0x780};
    return out;'''),
('''    assert(boot.info.pipeline == expected_handle && !boot.building && !boot.job);''','''    assert(boot.info.pipeline == expected_handle && !boot.building && !boot.job);
    assert(!boot.info.native_mesh_rmw_binding && !boot.info.native_mesh_rmw.atomic_word);'''),
('''static void check_required_graphics_revision(void) {''','''static void check_marker_publication(int success) {
    reset(ROOM, ROOM);
    Pipe selected = {.building = 1, .info = {.native_mesh_rmw_binding = 31}};
    Job *job = calloc(1, sizeof *job);
    assert(job);
    *job = (Job){.p = &selected, .worker = -1, .s = {.tag = 917, .native_mesh_rmw_marker = 1}};
    selected.job = job;
    A.inflight = A.external = 1;
    expected_compute = 0;
    native_result = success ? VK_SUCCESS : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    plat_mutex_lock(&P.lock);
    job_build(job, 0);
    A.external = 0;
    VkGraphicsPipelineUse use = {0};
    assert(graphics_acquire_locked(&selected, &use) == success);
    if (success) {
        assert(use.info == &selected.info && use.info->native_mesh_rmw_binding == 31);
        assert(use.info->native_mesh_rmw.c0_byte == 0x780 && use.info->native_mesh_rmw.storage_binding == 5);
    } else assert(!selected.info.native_mesh_rmw.atomic_word);
    plat_mutex_unlock(&P.lock);
    if (success) vk_pipeline_graphics_release(&use);
}

static void check_required_graphics_revision(void) {'''),
('''    check_optional_startup_required_seed();
    check_required_graphics_revision();''','''    check_optional_startup_required_seed();
    check_marker_publication(1);
    check_marker_publication(0);
    check_required_graphics_revision();''')
]
for a,b in changes:
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
final = s.replace('\n','\r\n') if '\r\n' in original else s
(stage/'edit'/path).write_bytes(final.encode())
patch = ''.join(unified_diff(original.splitlines(True),final.splitlines(True),f'a/{path.as_posix()}',f'b/{path.as_posix()}'))
name='tests/native_mesh_rmw_marker_check.py'
source=(stage/'edit'/name).read_text()
patch += f'diff --git a/{name} b/{name}\nnew file mode 100644\n'
patch += ''.join(unified_diff([],source.splitlines(True),'/dev/null',f'b/{name}'))
(stage/'native-mesh-marker-fixtures.patch').write_bytes(patch.encode())