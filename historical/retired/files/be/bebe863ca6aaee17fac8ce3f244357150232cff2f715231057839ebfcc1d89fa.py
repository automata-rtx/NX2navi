"""Check exact transfer eligibility and deferred installation of a mixed LOAD attachment."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from present_source_check import ROOT, function, functions, section


def fixture(root):
    tex, xfer, replay, draw, header = ((root / name).read_text() for name in
        ('vk_texture.c', 'vk_exec_xfer.c', 'vk_exec.c', 'vk_exec_draw.c', 'vk_exec.h'))
    for entry, capture in (('prepare_ordered_clear', 'vk_exec_clear_capture'),
                           ('prepare_ordered_buffer_to_texture', 'vk_exec_buffer_to_texture_capture'),
                           ('prepare_ordered_texture_to_texture', 'vk_exec_texture_to_texture_capture')):
        source = function(replay, entry)
        assert source.index('image_write_input_position(ex)') < source.index('prepare_bound_texture_relocation')
        assert source.index('prepare_bound_texture_relocation') < source.index(capture)
    source = function(replay, 'vk_exec_graphics_pass_capture_seeded')
    assert source.index('prepare_bound_texture_relocation') < source.index('vk_texture_alias_target_capture')
    source = function(xfer, 'vk_exec_clear_commit')
    assert source.index('vkCmdClearColorImage') < source.index('vk_texture_write_target_clear_written')
    source = function(xfer, 'clear_tex')
    assert source.index('vkCmdClearColorImage') < source.index('vk_texture_alias_clear_written')
    assert source.index('vkCmdClearDepthStencilImage') < source.index('vk_texture_alias_clear_written')
    assert source.index('vk_texture_gpu_written') < source.index('vk_texture_alias_clear_written')
    source = function(tex, 'write_target_finish')
    assert source.index('write_target_recorded') < source.index('image_alias_clear_written_locked')
    assert source.index('image_alias_clear_written_locked') < source.index('nvn_texture_pin_release')
    source = function(xfer, 'copy_t2t')
    assert source.index('image_copy_record') < source.index('vk_texture_alias_transfer_written')
    source = function(draw, 'graphics_record_state')
    assert source.index('vk_exec_targets_prepare(ex)') < source.index('if (vk_exec_recording_failed())')
    capture = function(replay, 'graphics_pass_capture')
    assert capture.index('if (seed)') < capture.index('vk_texture_alias_target_image(seed)') < capture.index('vk_texture_target_loan(tex')
    assert 'if (first_seed == 9 && !after_barrier' in capture
    select = function(draw, 'graphics_draw_select')
    assert select.index('graphics_pool_prepare(') < select.index('graphics_load_peers_prepare(') < select.index('graphics_descriptors_ready(')
    plane_layout = (root / 'vk_texture_alias_bytes.h').read_text()
    clear_planes = section(plane_layout, 'enum { VK_TEXTURE_ALIAS_MAX_PLANES', '#define VK_TEXTURE_ALIAS_MAX_BYTES')
    clear_planes += section(plane_layout, 'typedef struct {\n    VkBufferImageCopy copy;', '// Every plane in the host stage')
    clear_planes += functions(plane_layout, 'texture_alias_selected_planes', 'texture_alias_clear_planes')
    all_peers = section(header, 'typedef enum {\n    VK_EXEC_GRAPHICS_COMPAT,', 'void vk_exec_graphics_failure_set(')
    pass_result = section(header, 'typedef enum {\n    VK_EXEC_GRAPHICS_PASS_READY,', 'typedef struct VkExecGraphicsPassShape {\n    VkExecTarget color[8]')
    return r"""
#include <assert.h>
#include <stdio.h>
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "resource_image_write.h"
#include "tex.h"
#define HANDLE(type, value) ((type)(uintptr_t)(value))
enum { VK_TEXTURE_ALIAS_MAX_BYTES = 1024*1024 };
int nvn_fmt_bpb(int f, int *w, int *h) {
    *w = *h = 1;
    return f == NVN_FORMAT_R8 ? 1 : f == NVN_FORMAT_R32UI ? 4 : 0;
}
int tex_vk_format(int f, TexVkFormat *format) {
    if (f != NVN_FORMAT_R8 && f != NVN_FORMAT_R32UI) return 0;
    *format = (TexVkFormat){.vk = f == NVN_FORMAT_R8 ? VK_FORMAT_R8_UNORM : VK_FORMAT_R32_UINT};
    format->ideal = format->vk;
    return 1;
}
typedef struct { int unused; } Sub;
static int sub_format(const tex_t *t, Sub *ignored) {
    (void)ignored;
    return t && (t->d.format == NVN_FORMAT_R8 || t->d.format == NVN_FORMAT_R32UI);
}
""" + clear_planes + functions(tex, 'vk_texture_alias_region_transfer') + '\n' + functions(
    xfer, 'int_format', 'vk_exec_clear_alias_candidate', 'vk_exec_texture_to_texture_alias_candidate') + '\n' + section(
    tex, 'typedef struct {\n    uint64_t addr;', '// What makes two images interchangeable') + r"""
typedef struct Tex {
    tex_t t;
    VkTexImage pub;
    VmaAllocation alloc;
    uint64_t bytes, content_revision;
    int released, superseded, overwritten, retiring;
    RcInterval *image_private_mapping, *alias_full_demand;
    uint32_t image_private_mapping_count, alias_full_count;
    TexKey key;
} Tex;
struct VkTextureAliasRead {
    const tex_t *receiver;
    TexKey key;
    VkTexImage result;
    VmaAllocation allocation;
    uint64_t guest_bytes, placement_bytes, predecessor_serial, predecessor_revision;
    uint32_t mapping_count, demand_count;
    RcInterval *receiver_mapping, *demands;
    VkMemoryImageHold *target_hold;
    VkImage predecessor;
    int uploaded, target_replaced, predecessor_dormant;
};
static nvn_hmap by_key = {.klen = sizeof(TexKey)};
static int locked, original_current, output_current, gpu_emitted, ownership_replacements, image_retired, prepared;
static VkImage emitted_image;
static unsigned resumes, rebinds, n_restarts;
static uint64_t alias_dormant_target_replacements;
static void lock(void) { assert(!locked); locked = 1; }
static void unlock(void) { assert(locked); locked = 0; }
int vk_texture_alias_read_current(VkTextureAliasRead *seed) {
    return original_current && seed->predecessor && !seed->target_replaced;
}
int vk_texture_render_target_load_current(VkImage actual, uint64_t address) {
    return output_current && actual == emitted_image && address;
}
void resource_image_prepare_mapped(uint64_t image, uint64_t address, uint64_t size,
    const RcInterval *map, uint32_t count) {
    assert(image == 87 && address && size == 8192 && map && count == 1 && !gpu_emitted);
    prepared++;
}
static int image_owner_replaced(Tex *e, VkImage next) {
    assert(locked && gpu_emitted && e->pub.image == HANDLE(VkImage, 85) && next == emitted_image);
    ++ownership_replacements;
    return 0;
}
static void compatibility_invalidate(Tex *e) { assert(locked && e); }
VkMemoryImageHold *vk_mem_image_hold(VkImage image) {
    assert(image == emitted_image);
    return HANDLE(VkMemoryImageHold *, 80);
}
int vk_exec_image_gone(VkImage old) { assert(locked && old == HANDLE(VkImage, 85)); return 1; }
void vk_defer_image_reclaim(VkImage old, VmaAllocation a, VkDeviceSize bytes) {
    assert(locked && old == HANDLE(VkImage, 85) && a == HANDLE(VmaAllocation, 90) && bytes == 8192);
    image_retired++;
}
static void tex_gen_bump(uint64_t address) { assert(locked && address); }
static void texture_resume_use(Tex *e) {
    assert(locked && gpu_emitted && e->released);
    e->released=0;
    ++resumes;
}
static void texture_rebind_object(Tex *e, const tex_t *replacement) {
    assert(locked && gpu_emitted && !e->released && e->t.serial != replacement->serial);
    e->t = *replacement;
    ++rebinds;
}
void vk_dlaa_hud_write(VkImage image) { assert(image == emitted_image); }
static void gpu_written_prepared(Tex *e) {
    assert(locked && gpu_emitted && e->pub.image == emitted_image && prepared);
    ++e->content_revision;
}
RcRegistryPosition vk_exec_resource_position(void) { return (RcRegistryPosition){2, 8}; }
static int image_alias_note_written(Tex *e, const NVNcopyRegion *region, uint32_t bpp, RcRegistryPosition p) {
    assert(locked && gpu_emitted && e->pub.image == emitted_image && !region && bpp == 0);
    assert(p.scene == 2 && p.ordinal == 9 && e->image_private_mapping_count == 1 && e->alias_full_count == 3);
    output_current = 1;
    return 1;
}
void rt_fatal(const char *fmt, ...) { (void)fmt; abort(); }
""" + functions(tex, 'image_alias_predecessor_matches', 'vk_texture_alias_target_current', 'vk_texture_alias_target_replacement',
                'vk_texture_alias_target_prepare_replacement', 'vk_texture_alias_target_record_replacement',
                'vk_texture_alias_read_intervals') + r"""
typedef struct VkExecPreparationFailure VkExecPreparationFailure;
typedef struct VkExecGraphicsPass VkExecGraphicsPass;
typedef struct { VkImage image; } VkExecTarget;
typedef struct { VkTextureAliasRead *load_seed; const RcRegistryImageWriteExtent *extents; uint32_t extent_count; } VkExecTargetBinding;
struct VkExecGraphicsPass {
    struct { VkExecTarget color[8], depth; } shape;
    const VkTextureTargetLoan *loan[9];
    VkExecTargetBinding bindings[9];
};
int vk_texture_target_loan_backing_current(const VkTextureTargetLoan *loan, const RcRegistryImageWriteExtent *e, uint32_t count) {
    return loan && e && count == 1;
}
""" + all_peers + pass_result + functions(replay, 'graphics_attachment_failure', 'graphics_attachment_peer_failure',
    'vk_exec_graphics_pass_attachment_peers', 'vk_exec_graphics_pass_attachment_read') + r"""
static void check_attachment_peers(VkTextureAliasRead *pending) {
    RcInterval target = {.mapping=17, .range={18,0x400,0x80}};
    RcInterval disjoint = {.mapping=28, .range={18,0x480,0x80}};
    RcInterval overlapping = {.mapping=38, .range={18,0x420,0x10}};
    RcInterval different = {.mapping=48, .range={19,0x400,0x80}};
    RcRegistryImageWriteExtent color = {.interval=disjoint}, depth = {.interval=different};
    RcInterval *original = pending->receiver_mapping;
    pending->receiver_mapping = &target;
    VkExecGraphicsPass pass = {.shape={.color={{pending->result.image},{HANDLE(VkImage,88)}},
        .depth={HANDLE(VkImage,89)}}, .loan={[1]=HANDLE(VkTextureTargetLoan*,71),[8]=HANDLE(VkTextureTargetLoan*,72)},
        .bindings={{.load_seed=pending}, {.extents=&color,.extent_count=1},
                                                [8]={.extents=&depth,.extent_count=1}}};
    VkExecPreparationFailure why = {0};
    assert(vk_exec_graphics_pass_attachment_peers(&pass,&why) && !why.owner);
    assert(vk_exec_graphics_pass_attachment_read(&pass,HANDLE(VkImage,91),&disjoint,1,17,&why) && !why.owner);
    assert(!vk_exec_graphics_pass_attachment_read(&pass,HANDLE(VkImage,91),&overlapping,1,19,&why));
    assert(why.owner == VK_EXEC_PREPARATION_IMAGE && why.reason == VK_EXEC_PREPARATION_FEEDBACK &&
           why.detail == 19 && why.range.mapping == 17 && why.peer.mapping == 38);
    why = (VkExecPreparationFailure){0};
    assert(!vk_exec_graphics_pass_attachment_read(&pass,HANDLE(VkImage,91),NULL,0,20,&why));
    assert(why.reason == VK_EXEC_PREPARATION_MAPPING && why.detail == 20);
    why = (VkExecPreparationFailure){0};
    depth.interval = overlapping;
    assert(!vk_exec_graphics_pass_attachment_peers(&pass,&why));
    assert(why.reason == VK_EXEC_PREPARATION_ATTACHMENT && why.detail == 8 && why.peer.mapping == 38);
    pending->receiver_mapping = original;
}
int main(void) {
    tex_t gpu = {.mem=HANDLE(uint8_t*,0x8000000000), .serial=5, .L.size=8192,
        .d={.width=128,.height=64,.target=NVN_TEXTURE_TARGET_2D,.levels=1,.samples=1,.format=NVN_FORMAT_R32UI}};
    tex_t cpu = gpu;
    cpu.mem = HANDLE(uint8_t*,0x10000);
    const NVNcopyRegion full = {0,0,0,128,64,1};
    p_clear_tex clear = {.tex=&gpu,.is_uint=1,.r=full,.mask=0xf,.c.u={1,0,0,0}};
    assert(vk_exec_clear_alias_candidate(&clear));
    clear.mask = 0x7;
    assert(!vk_exec_clear_alias_candidate(&clear));
    clear.mask = 0xf;
    clear.r.width--;
    assert(!vk_exec_clear_alias_candidate(&clear));
    clear.r = full;
    clear.is_uint = 0;
    assert(!vk_exec_clear_alias_candidate(&clear));
    clear.c.u[0] = 0;
    assert(vk_exec_clear_alias_candidate(&clear));
    clear.has_view = clear.view.set_format = 1;
    clear.view.format = gpu.d.format;
    assert(vk_exec_clear_alias_candidate(&clear));
    clear.view.format = NVN_FORMAT_R8;
    assert(!vk_exec_clear_alias_candidate(&clear));
    clear.view.format = gpu.d.format;
    clear.view.set_levels = 1;
    clear.view.base_level = 1;
    assert(!vk_exec_clear_alias_candidate(&clear));
    VkTexImage array = {.levels = 2, .layers = 2, .aspect = VK_IMAGE_ASPECT_COLOR_BIT};
    VkTextureAliasLayout planes = {.count = 4, .bytes = 64, .planes = {
        {{.bufferOffset = 0, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}},1,16,1},
        {{.bufferOffset = 16, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,1}},1,16,1},
        {{.bufferOffset = 32, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,1,0,1}},1,16,1},
        {{.bufferOffset = 48, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,1,1,1}},1,16,1}}};
    assert(!texture_alias_clear_planes((VkImageSubresourceRange){VK_IMAGE_ASPECT_DEPTH_BIT,1,1,1,1}, &array, &planes));
    assert(!texture_alias_clear_planes((VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT,1,2,1,1}, &array, &planes));
    assert(texture_alias_clear_planes((VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT,1,1,0,1}, &array, &planes));
    assert(planes.count == 1 && planes.bytes == 48 && planes.planes[0].copy.bufferOffset == 32);
    p_copy_t2t copy = {.src=&cpu,.dst=&gpu,.sr=full,.dr=full};
    assert(vk_exec_texture_to_texture_alias_candidate(&copy));
    copy.dr.width--;
    assert(vk_exec_texture_to_texture_alias_candidate(&copy));
    copy.has_dv = copy.dv.set_format = 1;
    assert(!vk_exec_texture_to_texture_alias_candidate(&copy));
    copy.has_dv = 0;
    copy.src = NULL;
    assert(!vk_exec_texture_to_texture_alias_candidate(&copy));
    copy.src = &gpu;
    copy.dst = &cpu;
    assert(!vk_exec_texture_to_texture_alias_candidate(&copy));

    Tex old = {.t=gpu,.pub={.image=HANDLE(VkImage,85),.addr=(uintptr_t)gpu.mem},.alloc=HANDLE(VmaAllocation,90),
        .bytes=8192,.content_revision=4,.key.addr=(uintptr_t)gpu.mem,.released=1,.superseded=1};
    assert(!nvn_hm_put(&by_key, &old.key, &old));
    RcInterval mapping[1] = {0}, demands[3] = {0};
    tex_t recreated = gpu;
    recreated.serial++;
    VkTextureAliasRead pending = {.receiver=&recreated,.key=old.key,
        .result={.image=HANDLE(VkImage,87),.addr=old.pub.addr},.allocation=HANDLE(VmaAllocation,97),
        .guest_bytes=8192,.placement_bytes=32768,.mapping_count=1,.demand_count=3,
        .receiver_mapping=mapping,.demands=demands,.predecessor=old.pub.image,
        .predecessor_serial=gpu.serial,.predecessor_revision=4,.predecessor_dormant=1};
    assert(image_alias_predecessor_matches(&pending,&old));
    old.pub.gone=1;assert(!image_alias_predecessor_matches(&pending,&old));old.pub.gone=0;
    old.released=0;assert(!image_alias_predecessor_matches(&pending,&old));old.released=1;
    original_current = 1;
    assert(!vk_texture_alias_target_prepare_replacement(&pending)); // no upload yet
    pending.uploaded = 1;
    original_current = 0;
    assert(!vk_texture_alias_target_prepare_replacement(&pending)); // stale real input
    original_current = 1;
    assert(vk_texture_alias_target_prepare_replacement(&pending));
    check_attachment_peers(&pending);
    assert(old.t.serial == gpu.serial && old.released && old.superseded && !resumes && !rebinds);
    assert(old.pub.image == HANDLE(VkImage,85) && prepared == 1 && !ownership_replacements && !image_retired);
    gpu_emitted = 1, emitted_image = pending.result.image;
    vk_texture_alias_target_record_replacement(&pending);
    assert(pending.target_replaced && !pending.allocation && !pending.demands && !pending.receiver_mapping);
    assert(!old.released && !old.superseded && old.t.serial==recreated.serial && resumes==1 && rebinds==1);
    assert(alias_dormant_target_replacements==1 && n_restarts==1);
    assert(old.pub.image == emitted_image && old.alloc == HANDLE(VmaAllocation,97) && old.bytes == 32768);
    assert(old.image_private_mapping == mapping && old.alias_full_demand == demands && old.content_revision == 5);
    assert(image_retired == 1 && ownership_replacements == 1 && vk_texture_alias_target_current(&pending, emitted_image));
    assert(!vk_texture_alias_target_replacement(&pending));
    free(by_key.vals); free(by_key.keys);
    puts("Ordered image writers: exact transfer eligibility, mixed LOAD disjoint peers, feedback/mapping negatives, predecessor preserved until issue");
}
"""


def main():
    cc = Path(os.environ.get('CC') or shutil.which('clang') or '').resolve()
    if not cc.is_file():
        raise SystemExit('Clang is required (set CC)')
    vma = Path(os.environ.get('VMA_INCLUDE', cc.parent.parent / 'include' / 'vma'))
    env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get('PATH', ''))
    root = Path(env.get('IMAGE_WRITER_CHECK_SOURCE', ROOT / 'runtime'))
    with tempfile.TemporaryDirectory(prefix='image-writer-') as temp:
        source = Path(temp) / 'check.c'
        exe = Path(temp) / ('check.exe' if os.name == 'nt' else 'check')
        source.write_text(fixture(root))
        subprocess.run([str(cc), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=undefined', '-fsanitize-trap=undefined',
                        '-I' + str(root), '-I' + str(ROOT / 'runtime'), '-I' + str(vma), str(source), '-o', str(exe)],
                       env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)


if __name__ == '__main__':
    main()
