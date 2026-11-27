"""Test the selected native sample's actual renderer layout decision."""
from pathlib import Path
import hashlib
import json
import os
import subprocess
import tempfile


here = Path(__file__).resolve().parent
file = here.parent / 'rebase-fea898a1/runtime/vk_image_plane_draw.inc'
source = file.read_text()
begin = source.index('static VkImageLayout plane_sample_layout(')
end = source.index('\nstatic int plane_sample_bind(', begin)

prefix = r'''
#include <assert.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>
typedef struct {uint64_t backing, offset, size;} RcSourceRange;
typedef struct {uint64_t scene, ordinal;} RcRegistryPosition;
typedef struct {RcSourceRange range;} RcInterval;
typedef struct {VkImage image; VkImageAspectFlags aspect; VkFormat format; VkImageUsageFlags usage;} VkTexImage;
typedef struct {VkTexImage recipe; RcInterval interval;} VkImagePlane;
typedef struct {struct {uint64_t image;} binding; RcSourceRange range;} VkExecTargetBinding;
typedef struct {unsigned aspect, level, base_layer, layers, format;} VkExecTarget;
typedef struct {unsigned feedback;} VkPipeState;
typedef struct {struct {VkPipeState st;} B; unsigned plane_feedback_sampled; RcRegistryPosition plane_feedback_at;} DrawCtx;
typedef struct {int in_pass, nfbl; unsigned target_binding_mask, fbl_mask;
 VkImage feedback_image; VkExecTargetBinding target_bindings[9]; VkExecTarget color[8], depth; DrawCtx *dc;} VkExec;
typedef struct {unsigned stage;} VkPipeBinding;
typedef struct {uint64_t topology; unsigned count, unknown;
 struct {RcSourceRange range;} extents[9];} VkNativeEffectSet;
enum {GFX_STAGE_CS, GFX_STAGE_FS, VK_FEEDBACK_LAYOUT};
static struct {unsigned feedback;} vk;
static unsigned writes;
static RcRegistryPosition at;
static uint64_t vk_native_effect_topology(void) {return 1;}
static typeof(vk) *vk_ctx(void) {return &vk;}
static int in_fbl(const VkExec *ex, VkImage image) {return ex->nfbl && ex->feedback_image==image;}
static uint32_t feedback_writes(const VkExec *ex, const VkPipeState *s) {(void)ex;(void)s;return writes;}
static RcRegistryPosition vk_exec_resource_position(void) {return at;}
static int rc_registry_position_compare(RcRegistryPosition a, RcRegistryPosition b) {return a.scene!=b.scene || a.ordinal!=b.ordinal;}
static int rc_range_overlap(RcSourceRange a,RcSourceRange b) {
 return a.backing==b.backing && a.offset<b.offset+b.size && b.offset<a.offset+a.size;
}
static void vk_native_effect_note(VkNativeEffectSet *set,uint64_t address,uint64_t size,VkImage image,unsigned slot) {
 (void)image; (void)slot;
 if (address==0xdead) set->unknown=1;
 else set->extents[set->count++].range=(RcSourceRange){77,address>=0x8000?address-0x8000:address,size};
}
'''

test = r'''
int main(void) {
 VkImage sample=(VkImage)(uintptr_t)10, different=(VkImage)(uintptr_t)20;
 VkImagePlane plane={{sample,VK_IMAGE_ASPECT_DEPTH_BIT,VK_FORMAT_D32_SFLOAT,
      VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT},{{77,0x1000,0x400}}};
 const VkPipeBinding frag={GFX_STAGE_FS}, compute={GFX_STAGE_CS};
 at=(RcRegistryPosition){9,8};
 DrawCtx ctx={.B.st.feedback=2,.plane_feedback_sampled=0x100,.plane_feedback_at=at};
 VkExec ex={.in_pass=1,.nfbl=1,.dc=&ctx,.feedback_image=different,.fbl_mask=0x100,.target_binding_mask=0x100};
 ex.target_bindings[8]=(VkExecTargetBinding){{20},{1,0x2000,0x100}};
 ex.depth=(VkExecTarget){VK_IMAGE_ASPECT_DEPTH_BIT,0,0,1,VK_FORMAT_D32_SFLOAT};
 assert(plane_sample_layout(&ex,&frag,&plane)==VK_IMAGE_LAYOUT_GENERAL);
 ex.target_bindings[8].range.offset=0x9000; // Distinct image and guest address, same canonical bytes.
 assert(plane_sample_layout(&ex,&frag,&plane)==VK_IMAGE_LAYOUT_UNDEFINED);
 ex.target_bindings[8].range.offset=0xdead;
 assert(plane_sample_layout(&ex,&frag,&plane)==VK_IMAGE_LAYOUT_UNDEFINED);
 ex.target_bindings[8]=(VkExecTargetBinding){{10},{1,0x1000,0x400}};
 ex.feedback_image=sample;
 vk.feedback=VK_FEEDBACK_LAYOUT;
 assert(plane_sample_layout(&ex,&frag,&plane)==VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT);
 assert(plane_sample_layout(&ex,&compute,&plane)==VK_IMAGE_LAYOUT_UNDEFINED);
 writes=0x100;
 assert(plane_sample_layout(&ex,&frag,&plane)==VK_IMAGE_LAYOUT_UNDEFINED);
 writes=0;
 ctx.plane_feedback_at.ordinal--;
 assert(plane_sample_layout(&ex,&frag,&plane)==VK_IMAGE_LAYOUT_UNDEFINED);
 ctx.plane_feedback_at=at;
 ex.depth.base_layer=1;
 assert(plane_sample_layout(&ex,&frag,&plane)==VK_IMAGE_LAYOUT_UNDEFINED);
 ex.in_pass=0;
 assert(plane_sample_layout(&ex,&compute,&plane)==VK_IMAGE_LAYOUT_GENERAL);
}
'''

compiler = Path(os.environ['CC'])
env = dict(os.environ, PATH=str(compiler.parent) + os.pathsep + os.environ['PATH'])
with tempfile.TemporaryDirectory(prefix='plane-layout-', dir=here) as temporary:
    fixture = Path(temporary) / 'check.c'
    fixture.write_text(prefix + source[begin:end] + test, encoding='utf-8')
    executable = fixture.with_suffix('.exe')
    subprocess.run([str(compiler), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                    '-fsanitize-trap=all', str(fixture), '-o', str(executable)], env=env, check=True)
    subprocess.run([str(executable)], env=env, check=True)

receipt = {'selected_layout_checks': 9, 'status': 'pass', 'source_sha256': hashlib.sha256(file.read_bytes()).hexdigest()}
(here / 'plane-layout.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
