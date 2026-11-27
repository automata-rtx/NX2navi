
from difflib import unified_diff
from pathlib import Path

root=Path("build/private-temporal-pass-work/compute-color")
patch=""
def replace(s,a,b):
    assert s.count(a)==1,a
    return s.replace(a,b,1)
def stage(path,fn):
    global patch
    old=Path(path).read_text(encoding="utf-8")
    new=fn(old)
    out=root/path
    out.parent.mkdir(parents=True,exist_ok=True)
    out.write_text(new,encoding="utf-8",newline="\n")
    patch+="".join(unified_diff(old.splitlines(keepends=True),new.splitlines(keepends=True),"a/"+path,"b/"+path))

def vk_header(s):
    s=replace(s,'''// Read only from a current registration's already-selected committed pin. No resolver/upload/COW enters preflight.''',
'''// The selected compute replacement carries the actual image through command recording and into HUD/FG
// if used. Possible whole-plane projection is optional and requires the same declared physical mapping.
enum { VK_TEXTURE_COLOR_BLIT_MAPPINGS = 8 };
typedef struct {
    VkImage image;
    VkMemoryImageHold *hold;
    RcRegistryPosition read;
    uint64_t address, bytes, serial;
    VkFormat format;
    VkExtent2D extent;
    uint32_t mapping_count;
    RcInterval mapping[VK_TEXTURE_COLOR_BLIT_MAPPINGS];
} VkTextureColorBlitSource;
int vk_texture_effect_color_blit(int id, VkTexImage *, view_t *, int *has_view, uint64_t *source_size,
                                VkTextureColorBlitSource *);
void vk_texture_storage_blit_written(const VkTextureColorBlitSource *, const VkImageBlit *);
// Read only from a current registration's already-selected committed pin. No resolver/upload/COW enters preflight.''')
    return s

def dlaa_header(s):
    return replace(s,'''                         const struct VkDlaaSceneEffects *effects);''',
'''                         const struct VkDlaaSceneEffects *effects, const VkTextureColorBlitSource *output);''')

def texture(s):
    s=replace(s,'''int vk_texture_effect_image(int id, int exact, VkTexImage *out, view_t *view, int *has_view,
                            uint64_t *source_size, VkPinnedTextureWrite *capture) {''',
'''static void texture_color_blit_capture(const Tex *e, const view_t *view, int has_view, VkTextureColorBlitSource *out) {
    *out = (VkTextureColorBlitSource){.image = e->pub.image, .hold = vk_mem_image_hold(e->pub.image),
        .read = vk_exec_resource_position(), .address = e->pub.addr, .bytes = e->t.L.size, .serial = e->t.serial,
        .format = e->pub.format, .extent = {e->pub.width, e->pub.height}};
    VkTextureAliasLayout layout;
    const uint32_t count = e->image_private_mapping_count;
    if (!nvn_gpu_only(e->pub.addr) || e->pub.type != VK_IMAGE_TYPE_2D || e->pub.aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        e->pub.levels != 1 || e->pub.layers != 1 || e->pub.skip || e->t.d.target != NVN_TEXTURE_TARGET_2D ||
        e->t.d.width != e->pub.width || e->t.d.height != e->pub.height ||
        !count || count > VK_TEXTURE_COLOR_BLIT_MAPPINGS || !image_alias_material_layout(e, &layout) ||
        !rc_registry_position_valid(out->read) ||
        (has_view && ((view->set_format && view->format != e->t.d.format) ||
                     (view->set_levels && (view->base_level || view->nlevels != 1)) ||
                     (view->set_layers && (view->min_layer || view->nlayers != 1)) ||
                     (view->set_target && view->target != e->t.d.target) || view->set_swizzle || view->set_dsmode)))
        return;
    out->mapping_count = count;
    memcpy(out->mapping, e->image_private_mapping, count * sizeof *out->mapping);
}

static int texture_effect_image(int id, int exact, VkTexImage *out, view_t *view, int *has_view,
                                uint64_t *source_size, VkPinnedTextureWrite *capture, VkTextureColorBlitSource *color) {''')
    s=replace(s,'''        if (!pinned) vk_texture_use_images(&img->image, 1);
    }
    unlock();
    return result;
}

// Metadata only:''',
'''        if (!pinned) vk_texture_use_images(&img->image, 1);
        if (color) texture_color_blit_capture(e, view, *has_view, color);
    }
    unlock();
    return result;
}

int vk_texture_effect_image(int id, int exact, VkTexImage *out, view_t *view, int *has_view,
                            uint64_t *source_size, VkPinnedTextureWrite *capture) {
    return texture_effect_image(id, exact, out, view, has_view, source_size, capture, NULL);
}

int vk_texture_effect_color_blit(int id, VkTexImage *out, view_t *view, int *has_view, uint64_t *source_size,
                                VkTextureColorBlitSource *color) {
    *color = (VkTextureColorBlitSource){0};
    return texture_effect_image(id, 0, out, view, has_view, source_size, NULL, color);
}

// Metadata only:''')
    s=replace(s,'''void vk_texture_storage_written(VkImage image, uint64_t addr) {
    if (!image) return;
    lock();
    for (Tex *e = nvn_hm_get(&by_addr, &addr); e; e = e->next_at) {
        if (e->pub.image != image) continue;
        vk_texture_storage_bound_locked(&e->pub);
        break;
    }
    unlock();
}''',
'''static int texture_color_blit_complete(const Tex *e, const VkTextureColorBlitSource *source, const VkImageBlit *blit) {
    if (!source->hold || !source->mapping_count || e->pub.gone || e->pub.image != source->image ||
        e->pub.addr != source->address || e->t.serial != source->serial || e->t.L.size != source->bytes ||
        e->pub.format != source->format || e->pub.width != source->extent.width || e->pub.height != source->extent.height ||
        e->image_private_mapping_count != source->mapping_count || e->image_mapped_hold_count != source->mapping_count ||
        rc_registry_position_compare(source->read, vk_exec_resource_position())) return 0;
    VkImageSubresourceLayers subresource = blit->dstSubresource;
    if (subresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT || subresource.mipLevel || subresource.baseArrayLayer ||
        subresource.layerCount != 1 || blit->dstOffsets[0].x || blit->dstOffsets[0].y || blit->dstOffsets[0].z ||
        blit->dstOffsets[1].x != (int32_t)source->extent.width ||
        blit->dstOffsets[1].y != (int32_t)source->extent.height || blit->dstOffsets[1].z != 1) return 0;
    for (uint32_t i = 0; i < source->mapping_count; ++i) {
        const RcInterval expected = source->mapping[i], current = e->image_private_mapping[i];
        if (expected.address != current.address || expected.mapping != current.mapping ||
            !rc_range_equal(expected.range, current.range)) return 0;
    }
    return 1;
}

static void texture_storage_written(VkImage image, uint64_t addr,
                                    const VkTextureColorBlitSource *output, const VkImageBlit *blit) {
    if (!image) return;
    lock();
    for (Tex *e = nvn_hm_get(&by_addr, &addr); e; e = e->next_at) {
        if (e->pub.image != image) continue;
        vk_texture_storage_bound_locked(&e->pub);
        if (output && texture_color_blit_complete(e, output, blit)) {
            const VkImageSubresourceRange color = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            image_alias_clear_written_locked(e, &color);
        }
        break;
    }
    unlock();
}

void vk_texture_storage_written(VkImage image, uint64_t addr) {
    texture_storage_written(image, addr, NULL, NULL);
}

void vk_texture_storage_blit_written(const VkTextureColorBlitSource *output, const VkImageBlit *blit) {
    texture_storage_written(output->image, output->address, output, blit);
}''')
    return s

def draw(s):
    s=replace(s,'''    VkTexImage output;
    uint64_t size;
    VkDlaaSceneEffects scene;
} EffectFallbackCapture;''',
'''    VkTexImage output;
    uint64_t size;
    VkDlaaSceneEffects scene;
    VkTextureColorBlitSource blit;
} EffectFallbackCapture;''')
    s=replace(s,'''    VkTexImage captured_output={0};
    vk_texture_lock();''','''    VkTexImage captured_output={0};
    VkTextureColorBlitSource legacy_output={0};
    vk_texture_lock();''')
    s=replace(s,'''    VkFormat df = dst ? dst->format : VK_FORMAT_UNDEFINED;
    vk_texture_unlock();
    if (vk_texture_deferred() || !si || !di) return;
    if (packed_scene && vk_dlaa_scene_upscale(ex, sw, sh, dst, captured?&captured->scene:NULL)) {
        resource_effects_emitted();
        resource_image_written((uint64_t)(uintptr_t)di, dst_addr);
        vk_texture_storage_written(di, dst_addr);
        return;
    }''',
'''    VkFormat df = dst ? dst->format : VK_FORMAT_UNDEFINED;
    if (packed_scene && !captured && si && di && !vk_texture_deferred()) {
        captured_output = *dst;
        legacy_output = (VkTextureColorBlitSource){.image = di, .address = dst_addr, .hold = vk_mem_image_hold(di)};
    }
    vk_texture_unlock();
    if (vk_texture_deferred() || !si || !di) {
        vk_mem_image_release(legacy_output.hold);
        return;
    }
    int reconstructed = packed_scene && vk_dlaa_scene_upscale(ex, sw, sh, &captured_output,
        captured ? &captured->scene : NULL, captured ? &captured->blit : &legacy_output);
    vk_mem_image_release(legacy_output.hold);
    if (reconstructed) return;''')
    s=replace(s,'''        vk_texture_effect_image(NVN_HANDLE_TEX(ex->img[NVN_STAGE_CS][slot]),0,
            &candidate.output,&view,&has_view,&candidate.size,NULL)>0;''',
'''        vk_texture_effect_color_blit(NVN_HANDLE_TEX(ex->img[NVN_STAGE_CS][slot]),
            &candidate.output,&view,&has_view,&candidate.size,&candidate.blit)>0;''')
    s=replace(s,'''    if(!valid || !vk_dlaa_scene_effects(&candidate.scene))return 0;
    EffectFallbackCapture *capture=malloc(sizeof *capture);
    if(!capture)return 0;''',
'''    if (!valid || !vk_dlaa_scene_effects(&candidate.scene)) {
        vk_mem_image_release(candidate.blit.hold);
        return 0;
    }
    EffectFallbackCapture *capture = malloc(sizeof *capture);
    if (!capture) {
        vk_mem_image_release(candidate.blit.hold);
        return 0;
    }''')
    s=replace(s,'''    free(d->gpa_effects);free(d->images);free(d->fallback);''',
'''    if (d->fallback) vk_mem_image_release(d->fallback->blit.hold);
    free(d->gpa_effects);free(d->images);free(d->fallback);''')
    return s

def dlaa(s):
    s=replace(s,'''#include "resource_core_vma.h"''','''#include "resource_core_vma.h"
#include "resource_command_effects.h"''')
    s=replace(s,'''static int evaluate(VkExec *ex, const VkExecTarget *dst, const VkDlaaSceneEffects *effects, int early) {''',
'''static void dlaa_compute_blit_written(const VkTextureColorBlitSource *output, const VkImageBlit *blit) {
    // Seal the actual guest copy before HUD preparation may hand off a native prefix.
    resource_effects_emitted();
    resource_image_written((uint64_t)(uintptr_t)output->image, output->address);
    vk_texture_storage_blit_written(output, blit);
}

static int evaluate(VkExec *ex, const VkExecTarget *dst, const VkDlaaSceneEffects *effects, int early,
                    const VkTextureColorBlitSource *compute_output) {''')
    s=replace(s,'''    if (output.size) {
        resource_image_written((uint64_t)(uintptr_t)dst->image, output.offset);
        vk_texture_storage_written(dst->image, output.offset);
    }
    full_barrier(cb);''',
'''    if (compute_output) dlaa_compute_blit_written(compute_output, &b);
    else if (output.size) {
        resource_image_written((uint64_t)(uintptr_t)dst->image, output.offset);
        vk_texture_storage_written(dst->image, output.offset);
    }
    full_barrier(cb);''')
    s=s.replace('struct Size *reconstruction, uint32_t w, uint32_t h)', '''struct Size *reconstruction, const VkTextureColorBlitSource *compute_output,
                    uint32_t w, uint32_t h)''')
    s=replace(s,'''        target_owner = owner && texture == &owner->image ? dlaa_present_target(owner, target) :
            vk_texture_present_retain_image(texture, target);''',
'''        if (compute_output) {
            if (compute_output->image != target) return;
            target_owner = vk_texture_present_retain_held_image(compute_output->hold, target);
        } else target_owner = owner && texture == &owner->image ? dlaa_present_target(owner, target) :
            vk_texture_present_retain_image(texture, target);''')
    s=replace(s,'''hudless(ex, dst->image, dst->image, dst->img, NULL, dst->width, dst->height);''',
'''hudless(ex, dst->image, dst->image, dst->img, NULL, compute_output, dst->width, dst->height);''')
    s=replace(s,'''hudless(ex, e->out, VK_NULL_HANDLE, NULL, e, ow, oh);''',
'''hudless(ex, e->out, VK_NULL_HANDLE, NULL, e, NULL, ow, oh);''')
    s=replace(s,'''static void blit_scene(VkCommandBuffer cb, VkImage src, uint32_t sw, uint32_t sh, VkImage dst, uint32_t dw, uint32_t dh) {''',
'''static VkImageBlit blit_scene(VkCommandBuffer cb, VkImage src, uint32_t sw, uint32_t sh,
                              VkImage dst, uint32_t dw, uint32_t dh) {''')
    s=replace(s,'''                   sw == dw && sh == dh ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
}''',
'''                   sw == dw && sh == dh ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    return region;
}''')
    s=replace(s,'''                         const VkDlaaSceneEffects *effects) {
    if (!dl_active()) return 0;''',
'''                         const VkDlaaSceneEffects *effects, const VkTextureColorBlitSource *output) {
    if (!dl_active() || !output || !output->hold || output->image != dst->image || output->address != dst->addr) return 0;''')
    s=replace(s,'''        blit_scene(ex->cb, src, width, height, dst->image, dst->width, dst->height);
        full_barrier(ex->cb);
        if (vk_dlaa_hudless_wanted)
            hudless(ex, dst->image, dst->image, dst, NULL, dst->width, dst->height);''',
'''        VkImageBlit blit = blit_scene(ex->cb, src, width, height, dst->image, dst->width, dst->height);
        dlaa_compute_blit_written(output, &blit);
        full_barrier(ex->cb);
        if (vk_dlaa_hudless_wanted)
            hudless(ex, dst->image, dst->image, dst, NULL, output, dst->width, dst->height);''')
    s=replace(s,'''    if (!evaluate(ex, &out, effects, 0)) return 0;''','''    if (!evaluate(ex, &out, effects, 0, output)) return 0;''')

    # Once the real reconstruction and blit are recorded, any optional HUD relief sees an issued part.
    s=replace(s,'''    // Frame generation needs the tonemapped scene. The early forward resolve takes''',
'''    ex->recorded += 4;
    // Frame generation needs the tonemapped scene. The early forward resolve takes''')
    s=replace(s,'''    ex->recorded += 4;
    vk_exec_draw_new_cb();   // NGX''','''    vk_exec_draw_new_cb();   // NGX''')
    s=replace(s,'''        dlaa_compute_blit_written(output, &blit);
        full_barrier(ex->cb);
        if (vk_dlaa_hudless_wanted)''',
'''        dlaa_compute_blit_written(output, &blit);
        full_barrier(ex->cb);
        ex->recorded += 2;
        if (vk_dlaa_hudless_wanted)''')
    s=replace(s,'''        D.up = 1;
        ex->recorded += 2;
        D.early_outputs++;''','''        D.up = 1;
        D.early_outputs++;''')
    s=s.replace('evaluate(ex, NULL, NULL, 1)', 'evaluate(ex, NULL, NULL, 1, NULL)')
    s=s.replace('evaluate(ex, NULL, NULL, 0)', 'evaluate(ex, NULL, NULL, 0, NULL)')
    s=s.replace('evaluate(ex, c, NULL, 0)', 'evaluate(ex, c, NULL, 0, NULL)')
    return s


def test(s):
    s=replace(s,'''typedef struct {int unused;} view_t;
typedef struct {VkImage image;uint64_t addr;unsigned width,height,aspect,type,samples,format,gone;} VkTexImage;''',
'''typedef struct {
    unsigned set_format,format,set_levels,base_level,nlevels,set_layers,min_layer,nlayers,set_target,target,set_swizzle,set_dsmode;
} view_t;
typedef struct {VkImage image;uint64_t addr;unsigned width,height,aspect,type,samples,format,gone,levels,layers,skip;} VkTexImage;
typedef struct {uint32_t width,height;} VkExtent2D;
typedef Subresource VkImageSubresourceLayers;
typedef struct {Subresource srcSubresource,dstSubresource; VkOffset3D srcOffsets[2],dstOffsets[2];} VkImageBlit;
#define NVN_TEXTURE_TARGET_2D 2
#define VK_TEXTURE_COLOR_BLIT_MAPPINGS 8
typedef struct {
    VkImage image;
    void *hold;
    RcRegistryPosition read;
    uint64_t address,bytes,serial;
    uint32_t format;
    VkExtent2D extent;
    uint32_t mapping_count;
    RcInterval mapping[VK_TEXTURE_COLOR_BLIT_MAPPINGS];
} VkTextureColorBlitSource;''')
    s=replace(s,'''typedef struct {VkTexImage output;uint64_t size;VkDlaaSceneEffects scene;} EffectFallbackCapture;''',
'''typedef struct {VkTexImage output;uint64_t size;VkDlaaSceneEffects scene;VkTextureColorBlitSource blit;} EffectFallbackCapture;''')
    s=replace(s,'''typedef struct Tex {VkTexImage pub;struct {struct {uint64_t size;} L;} t;RcRegistryWrite image_authority;struct Tex *next_at;} Tex;''',
'''typedef struct Tex {
    VkTexImage pub;
    struct {struct {uint64_t size;} L;uint64_t serial;struct {unsigned width,height,target,format;} d;} t;
    RcRegistryWrite image_authority;
    struct Tex *next_at;
    const RcInterval *image_private_mapping;
    uint32_t image_private_mapping_count,image_mapped_hold_count;
    int independent;
} Tex;
typedef struct { int unused; } VkTextureAliasLayout;
static int image_alias_material_layout(const Tex *e,VkTextureAliasLayout *layout){assert(layout);return e->independent;}
static unsigned color_holds;
static void *vk_mem_image_hold(VkImage image){assert(image);color_holds++;return (void*)(uintptr_t)image;}
static void vk_mem_image_release(void *hold){if(hold){assert(color_holds);color_holds--;}}
static RcRegistryPosition read_position={1,2};
static RcRegistryPosition vk_exec_resource_position(void){return read_position;}
static void texture_color_blit_capture(const Tex *,const view_t *,int,VkTextureColorBlitSource *);''')
    s=replace(s,'''static int vk_texture_effect_image(int id,int exact,VkTexImage*out,view_t*v,int*hv,uint64_t*size,VkPinnedTextureWrite*pin){assert(locks&&!exact&&!pin);(void)v;prepared++;if(!capture_ok||id<=0||id>=32||!slots[id])return 0;Tex *e=slots[id];*out=e->pub;*size=e->t.L.size;*hv=0;touch(e);vk_texture_use_images(&out->image,1);return 1;}''',
'''static int vk_texture_effect_color_blit(int id,VkTexImage*out,view_t*v,int*hv,uint64_t*size,VkTextureColorBlitSource *color) {
    assert(locks);prepared++;if(!capture_ok||id<=0||id>=32||!slots[id])return 0;
    Tex *e=slots[id];*out=e->pub;*size=e->t.L.size;*hv=0;touch(e);
    vk_texture_use_images(&out->image,1);texture_color_blit_capture(e,v,*hv,color);return 1;
}''')
    s=replace(s,'''static void blit_scene(VkCommandBuffer cb,VkImage s,unsigned sw,unsigned sh,VkImage d,unsigned dw,unsigned dh){assert(cb&&s&&d&&sw&&sh&&dw&&dh);blits++;}
static int vk_dlaa_hudless_wanted;
static void hudless(VkExec *ex,VkImage s,VkImage d,const VkTexImage *texture,void *reconstruction,unsigned w,unsigned h)
{(void)reconstruction;(void)ex;(void)s;(void)d;(void)texture;(void)w;(void)h;}''',
'''static VkImageBlit blit_scene(VkCommandBuffer cb,VkImage s,unsigned sw,unsigned sh,VkImage d,unsigned dw,unsigned dh) {
    assert(cb&&s&&d&&sw&&sh&&dw&&dh);blits++;events[event_count++]=6;
    return (VkImageBlit){.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.dstOffsets={{0,0,0},{dw,dh,1}}};
}
static int vk_dlaa_hudless_wanted;
static void hudless(VkExec *ex,VkImage s,VkImage d,const VkTexImage *texture,void *reconstruction,
                    const VkTextureColorBlitSource *output,unsigned w,unsigned h) {
    (void)reconstruction;assert(ex&&s==d&&texture&&output&&output->image==d&&output->hold&&w&&h);
    assert(event_count>=4 && events[event_count-1]==8);
    events[event_count++]=9;
}
static void resource_effects_emitted(void){events[event_count++]=7;}
static void vk_texture_storage_blit_written(const VkTextureColorBlitSource *output,const VkImageBlit *region) {
    assert(output->image&&output->address&&output->hold&&region->dstSubresource.aspectMask==VK_IMAGE_ASPECT_COLOR_BIT);
    assert(event_count>=3&&events[event_count-3]==6&&events[event_count-2]==7&&events[event_count-1]==3);
    events[event_count++]=8;
}''')
    s=replace(s,'''body = function(texture, 'vk_texture_image_effect')''',
'''body = function(texture, 'vk_texture_image_effect')
body += function(texture, 'texture_color_blit_capture') + function(texture, 'texture_color_blit_complete')
body += function(dlaa, 'dlaa_compute_blit_written')
evaluate_body = function(dlaa, 'evaluate')
assert evaluate_body.index("vkCmdBlitImage(cb, shown") < evaluate_body.index("dlaa_compute_blit_written(") < evaluate_body.index("hudless(")''')
    s=replace(s,'''static int evaluate(VkExec*ex,const VkExecTarget*out,const VkDlaaSceneEffects*effects,int early){assert(out->image&&!early);evaluate_count++;edge_fill(ex->cb,&D.color,&D.depth,-0.25f,-0.25f,effects);return evaluate_result;}''',
'''static int evaluate(VkExec*ex,const VkExecTarget*out,const VkDlaaSceneEffects*effects,int early,
                    const VkTextureColorBlitSource *output) {
    assert(out->image&&!early);evaluate_count++;edge_fill(ex->cb,&D.color,&D.depth,-0.25f,-0.25f,effects);
    if(evaluate_result) {
        VkImageBlit region=blit_scene(ex->cb,99,64,64,out->image,out->width,out->height);
        dlaa_compute_blit_written(output,&region);
    }
    return evaluate_result;
}''')
    s=replace(s,'''body += draw[start:end]
body += 'if(dst)used=*dst;vk_texture_unlock();}\\n' '''.rstrip(),
'''body += draw[start:end]
body += '(void)legacy_output;if(dst)used=*dst;vk_texture_unlock();}\\n' ''')
    s=s.replace('vk_dlaa_scene_upscale(&ex,64,64,&d.fallback->output,&scene)', 'vk_dlaa_scene_upscale(&ex,64,64,&d.fallback->output,&scene,&d.fallback->blit)')
    s=s.replace('free(d.fallback);', 'vk_mem_image_release(d.fallback->blit.hold);free(d.fallback);')
    s=replace(s,''' edge_fill(ex.cb,&D.color,&D.depth,0,0,&scene);assert(copy_count==before);
 vk_mem_image_release(d.fallback->blit.hold);''',
''' edge_fill(ex.cb,&D.color,&D.depth,0,0,&scene);assert(copy_count==before);
 // The real early-composite adapter records the selected guest write immediately, before its HUD handoff.
 D.early=1;D.composite=93;D.up=0;vk_dlaa_hudless_wanted=1;event_count=0;
 assert(vk_dlaa_scene_upscale(&ex,64,64,&d.fallback->output,&scene,&d.fallback->blit));
 assert(event_count==5&&events[0]==6&&events[1]==7&&events[2]==3&&events[3]==8&&events[4]==9);
 D.early=D.composite=D.up=vk_dlaa_hudless_wanted=0;
 // Only an exact independently placed logical plane, actual complete box and the original mapping qualify.
 Tex plane={.pub={.image=11,.addr=UINT64_C(0xf000000000001000),.width=80,.height=80,.aspect=1,.type=2,
    .samples=1,.format=3,.levels=1,.layers=1},.t={.L.size=25600,.serial=42,.d={80,80,2,63}},
    .image_private_mapping_count=1,.image_mapped_hold_count=1,.independent=1};
 RcInterval mapping={.address=plane.pub.addr,.mapping=88,.range={19,0,25600}};
 plane.image_private_mapping=&mapping;
 view_t identity={.set_format=1,.format=63};
 VkTextureColorBlitSource exact;
 texture_color_blit_capture(&plane,&identity,1,&exact);
 VkImageBlit exact_box={.dstSubresource={1,0,0,1},.dstOffsets={{0,0,0},{80,80,1}}};
 assert(texture_color_blit_complete(&plane,&exact,&exact_box));
 --exact_box.dstOffsets[1].x;assert(!texture_color_blit_complete(&plane,&exact,&exact_box));++exact_box.dstOffsets[1].x;
 exact_box.dstSubresource.mipLevel=1;
 assert(!texture_color_blit_complete(&plane,&exact,&exact_box));exact_box.dstSubresource.mipLevel=0;
 ++mapping.mapping;assert(!texture_color_blit_complete(&plane,&exact,&exact_box));--mapping.mapping;
 ++read_position.ordinal;assert(!texture_color_blit_complete(&plane,&exact,&exact_box));--read_position.ordinal;
 ++plane.t.serial;assert(!texture_color_blit_complete(&plane,&exact,&exact_box));--plane.t.serial;
 vk_mem_image_release(exact.hold);
 identity.format=62;
 texture_color_blit_capture(&plane,&identity,1,&exact);
 assert(!exact.mapping_count&&!texture_color_blit_complete(&plane,&exact,&exact_box));vk_mem_image_release(exact.hold);
 vk_mem_image_release(d.fallback->blit.hold);''')
    s=replace(s,''' rc_registry_destroy(registry);''',''' assert(!color_holds);
 rc_registry_destroy(registry);''')
    return s

def size_test(s):
    return replace(s,'''features += section(source, 'static int ngx_sr_create_opaque(', 'static int evaluate(')''',
'''features += section(source, 'static int ngx_sr_create_opaque(', 'static void dlaa_compute_blit_written(')''')

stage("runtime/vk.h",vk_header)
stage("runtime/vk_dlaa.h",dlaa_header)
stage("runtime/vk_texture.c",texture)
stage("runtime/vk_exec_draw.c",draw)
stage("runtime/vk_dlaa.c",dlaa)
stage("tests/tensor_effect_outputs_check.py",test)
stage("tests/temporal_size_check.py",size_test)
(root/"compute-color-output.patch").write_text(patch,encoding="utf-8",newline="\n")
