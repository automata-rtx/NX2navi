"""The published image identity must describe the descriptor's actual view, including stand-ins."""
from pathlib import Path
import os
import subprocess
import tempfile
from bind_recipe_check import function

ROOT = Path(__file__).resolve().parents[1]
CC = Path(os.environ["CC"])
source = (ROOT / "runtime/vk_exec_draw.c").read_text()
prefix = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef uint64_t VkImage, VkImageView, VkSampler;
typedef int VkImageLayout;
#define VK_NULL_HANDLE 0
#define VK_IMAGE_LAYOUT_GENERAL 1
#define VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT 2
#define VK_IMAGE_ASPECT_DEPTH_BIT 1
#define VK_IMAGE_ASPECT_STENCIL_BIT 2
#define VK_IMAGE_VIEW_TYPE_3D 3
#define NVN_HANDLE_TEX(handle) ((int)((handle)&0xfffff))
enum { VK_TEXTURE_REGISTRATION_CURRENT, VK_TEXTURE_REGISTRATION_EXACT,
       VK_TEXTURE_REGISTRATION_ABSENT=-1, VK_TEXTURE_REGISTRATION_GONE=-2 };
typedef struct {VkSampler sampler;VkImageView imageView;VkImageLayout imageLayout;} VkDescriptorImageInfo;
typedef struct {uint16_t type;int flags,exact,format;} GfxShaderRes;
typedef struct {int dummy;} view_t;
typedef struct {VkImage image;int skip,aspect;} VkTexImage;
typedef struct {int mo_ovr_on;} TestDraw;
typedef struct {int nfbl;TestDraw *dc;} VkExec;
typedef struct {uint64_t registration;int native_slot;uint8_t canonical,refused;} VkTextureReadKey;
typedef struct {const VkTexImage *image;view_t view;int has_view,native_slot,historical;uint64_t registration;int canonical;} VkTextureSample;
typedef enum {VK_TEXTURE_SAMPLE_READY,VK_TEXTURE_SAMPLE_FALLBACK,VK_TEXTURE_SAMPLE_GONE,
              VK_TEXTURE_SAMPLE_ABSENT,VK_TEXTURE_SAMPLE_CANONICAL_REFUSED,VK_TEXTURE_SAMPLE_PREPARE} VkTextureSampleStatus;
enum {VK_TEXTURE_READ_REQUIRED=1,VK_TEXTURE_READ_FORCE_COMPAT=2};
static int vk_dlaa_swap_img,twin_dispatch;
static struct {struct {VkImageView view;} img[1];VkSampler samp_shadow,samp;} Z={{{9}},5,6};
static VkTexImage texture={7,2,0};
static const VkTexImage old_texture={18,0,0};
static const VkTexImage archived_child={19,0,0};
static int archived_child_ready;
static int history,raw_lookups,slot_offset,notes,failed,typed_ready,typed_refused,source_failures,selections;
static int gpa_pending, deferred, pending_requests;
static int vk_texture_deferred(void) {return deferred;}
static int vk_texture_sample_wait_gpa_locked(VkExec *ex,int logical) {
    assert(ex&&logical==1);
    if (!gpa_pending) return 0;
    pending_requests++;
    return deferred=1;
}
static void vk_exec_registration_gone(VkExec *ex,int logical){assert(ex&&logical==1);failed++;}
static void vk_exec_sample_source_refused(VkExec *ex,int logical){assert(ex&&logical==1);source_failures++;}
static int available=1,view_available=1;
static VkImage selected_image=7;
static int flat3d_pool_consuming;
static VkTextureSampleStatus vk_texture_history_flat3d_locked(int logical,const VkTexImage **out,void *plan){
    assert(logical==1&&!plan&&history==VK_TEXTURE_REGISTRATION_EXACT);
    *out=archived_child_ready?&archived_child:NULL;
    return *out?VK_TEXTURE_SAMPLE_READY:VK_TEXTURE_SAMPLE_PREPARE;
}
static const VkTexImage *vk_texture_by_id_locked(int id,view_t *v,int *hv);
static VkTextureSampleStatus vk_texture_resolve_sample_locked(int id,unsigned flags,VkTextureSample *out){
    assert(id==1);selections++;
    *out=(VkTextureSample){.native_slot=1+slot_offset,.historical=history};
    if(history==VK_TEXTURE_REGISTRATION_EXACT){out->image=&old_texture;return VK_TEXTURE_SAMPLE_READY;}
    if(history==VK_TEXTURE_REGISTRATION_GONE)return VK_TEXTURE_SAMPLE_GONE;
    if(history==VK_TEXTURE_REGISTRATION_ABSENT)return VK_TEXTURE_SAMPLE_ABSENT;
    if(typed_refused)return VK_TEXTURE_SAMPLE_CANONICAL_REFUSED;
    if(typed_ready){out->image=&texture;out->registration=382;out->canonical=!(flags&VK_TEXTURE_READ_FORCE_COMPAT);return VK_TEXTURE_SAMPLE_READY;}
    out->image=vk_texture_by_id_locked(out->native_slot,&out->view,&out->has_view);
    return VK_TEXTURE_SAMPLE_FALLBACK;
}
static int vk_texture_registration_expected_locked(int id,VkImage *image){assert(id==1&&!image);return history;}
static const VkTextureSample *graphics_sample(const GfxShaderRes *resource,uint64_t handle,VkTextureSample *out) {
    (void)resource;
    (void)handle;
    (void)out;
    return NULL;
}
static int registered_slot_locked(int id){return id+slot_offset;}
static void vk_texture_registration_note_locked(int id,const VkTexImage *image,const view_t *view,int hv){
    assert(id==1+slot_offset&&image&&view&&!hv);notes++;
}
static const VkTexImage *vk_texture_by_id_locked(int id,view_t *v,int *hv){
    assert(id==1+slot_offset);raw_lookups++;*v=(view_t){0};*hv=0;return available?&texture:NULL;
}
static const VkTexImage *vk_texture_exact_by_id_locked(int id,view_t *v,int *hv){return vk_texture_by_id_locked(id,v,hv);}
static const VkTexImage *vk_texture_writable_locked(const VkTexImage *i){return i;}
static VkImageView get_view_actual(VkExec *e,const VkTexImage *i,const view_t *v,int hv,uint16_t type,int storage,VkImage *actual,int required,VkTextureReadKey key){
    (void)key;
    (void)e;(void)v;(void)hv;(void)type;(void)storage;(void)required;
    *actual=i==&old_texture||i==&archived_child?i->image:selected_image;return view_available?8:0;
}
static int exact_child;
static int vk_texture_flat3d_selected_current_locked(VkTextureReadKey key,VkImage image){
    return exact_child&&key.registration&&image==17;
}
static int in_fbl(VkExec *e,VkImage i){(void)e;return i==7;}
static int vk_exec_view_aspect(const VkTexImage *i,const view_t *v,int hv){(void)i;(void)v;(void)hv;return 0;}
static VkSampler vk_sampler_point_by_id_locked(int id){(void)id;return 3;}
static VkSampler vk_sampler_compare_by_id_locked(int id){(void)id;return 3;}
static VkSampler vk_sampler_detail_by_id_locked(int id,int skip){(void)id;(void)skip;return 3;}
static VkSampler vk_sampler_by_id_locked(int id){(void)id;return 3;}
static int res_view_type(uint16_t type){return type==3?VK_IMAGE_VIEW_TYPE_3D:0;}
static int dummy_index(int type,int ms){(void)type;(void)ms;return 0;}
static VkImageView storage_dummy(int di,int format){(void)di;(void)format;return 10;}
'''
main = r'''
int main(void){
    TestDraw dc={0};VkExec ex={.nfbl=1,.dc=&dc};GfxShaderRes r={0};VkDescriptorImageInfo descriptor;VkImage image;
    assert(tex_info_full(&ex,&r,1,0,1,&descriptor,&image,0,NULL)==1);
    assert(image==7 && descriptor.imageView==8 && descriptor.imageLayout==2);
    view_available=0;
    assert(!tex_info_full(&ex,&r,1,0,1,&descriptor,&image,0,NULL));
    assert(!image && descriptor.imageView==9 && descriptor.imageLayout==1);
    assert(!tex_info_full(&ex,&r,1,1,0,&descriptor,&image,1,NULL));
    assert(!image && descriptor.imageView==10 && !descriptor.sampler && descriptor.imageLayout==1);
    available=0;view_available=1;
    assert(!tex_info_full(&ex,&r,1,0,0,&descriptor,&image,1,NULL));
    assert(!image && descriptor.imageView==9 && descriptor.imageLayout==1);
    available=1;
    assert(tex_info_full(&ex,&r,1,0,1,&descriptor,&image,1,NULL)==1);
    assert(image==7 && descriptor.imageView==8 && descriptor.imageLayout==2);
    selected_image=17;
    assert(tex_info_full(&ex,&r,1,0,1,&descriptor,&image,1,NULL)==1);
    assert(image==17 && descriptor.imageView==8 && descriptor.imageLayout==1);
    int previous=raw_lookups;history=VK_TEXTURE_REGISTRATION_EXACT;
    assert(!tex_info_full(&ex,&r,1,0,1,&descriptor,&image,1,NULL));
    assert(image==18 && descriptor.imageView==8 && raw_lookups==previous);
    history=VK_TEXTURE_REGISTRATION_ABSENT;
    assert(!tex_info_full(&ex,&r,1,0,1,&descriptor,&image,1,NULL));
    assert(!image && descriptor.imageView==9 && raw_lookups==previous);
    assert(!tex_info_full(&ex,&r,1,1,0,&descriptor,&image,1,NULL));
    assert(!image && descriptor.imageView==10 && raw_lookups==previous && !failed);
    history=VK_TEXTURE_REGISTRATION_GONE;
    descriptor.imageView=31;
    assert(!tex_info_full(&ex,&r,1,0,1,&descriptor,&image,1,NULL));
    assert(!image && descriptor.imageView==31 && raw_lookups==previous && failed==1);
    history=VK_TEXTURE_REGISTRATION_EXACT;
    assert(!tex_info_full(&ex,&r,1,1,0,&descriptor,&image,1,NULL));
    assert(!image && descriptor.imageView==31 && raw_lookups==previous && failed==2);
    history=0;slot_offset=8;selected_image=7;
    assert(tex_info_full(&ex,&r,1,0,1,&descriptor,&image,0,NULL)==1);
    assert(image==7&&raw_lookups==previous+1&&notes);
    typed_ready=1;
    VkTextureReadKey chosen;
    for(int demanded=0;demanded<=1;demanded++){
        assert(tex_info_full(&ex,&r,1,0,1,&descriptor,&image,demanded,&chosen)==1);
        assert(chosen.registration==382&&chosen.native_slot==9&&chosen.canonical&&image==7&&raw_lookups==previous+1);
    }
    VkTextureSample cache={0};
    int before=selections;
    assert(tex_info_full_sample(&ex,&r,1,0,1,&descriptor,&image,0,&chosen,&cache)==1);
    r.type=1;
    assert(tex_info_full_sample(&ex,&r,1,0,1,&descriptor,&image,0,&chosen,&cache)==1);
    assert(selections==before+1&&cache.canonical&&chosen.canonical&&image==7);
    r.type=3;selected_image=17;
    assert(tex_info_full_sample(&ex,&r,1,0,1,&descriptor,&image,0,&chosen,&cache)==1);
    assert(selections==before+2&&!cache.canonical&&!chosen.registration&&image==17);
    exact_child=1;
    assert(tex_info_full_sample(&ex,&r,1,0,1,&descriptor,&image,0,&chosen,&cache)==1);
    assert(selections==before+3&&!cache.canonical&&chosen.registration==382&&chosen.canonical&&image==17);
    cache=(VkTextureSample){0};history=VK_TEXTURE_REGISTRATION_EXACT;
    int failures_before=failed;
    assert(!tex_info_full(&ex,&r,1,0,1,&descriptor,&image,1,&chosen)&&failed==failures_before+1&&!image);
    archived_child_ready=1;
    assert(!tex_info_full(&ex,&r,1,0,1,&descriptor,&image,1,&chosen)&&image==19&&failed==failures_before+1);
    assert(raw_lookups==previous+1);
    history=0;
    r.type=0;selected_image=7;
    typed_refused=1;
    assert(!tex_info_full(&ex,&r,1,0,1,&descriptor,&image,0,&chosen));
    assert(chosen.refused&&!source_failures&&!image&&raw_lookups==previous+1);
    assert(!tex_info_full(&ex,&r,1,0,1,&descriptor,&image,1,&chosen));
    assert(chosen.refused&&source_failures==1&&!image&&raw_lookups==previous+1);
    gpa_pending=1;
    assert(!tex_info_full(&ex,&r,1,0,1,&descriptor,&image,1,&chosen));
    assert(deferred&&pending_requests==1&&source_failures==1&&!chosen.refused&&!image);
    assert(!tex_info_full(&ex,&r,1,0,1,&descriptor,&image,1,&chosen));
    assert(deferred&&pending_requests==1&&source_failures==1&&!chosen.refused&&!image);
    puts("descriptor provenance: incompatible/absent views retain only stand-in identity; valid views retain exact image");
}
'''
env = dict(os.environ, PATH=str(CC.parent) + os.pathsep + os.environ.get("PATH", ""))
work = ROOT / "build/test"
work.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix="descriptor-provenance-", dir=work) as temporary:
    path = Path(temporary) / "check.c"
    definition = source[source.index("static int tex_info_full_sample("):]
    path.write_text(prefix + function(definition,"tex_info_full_sample") + function(definition,"tex_info_full") + main)
    exe = path.with_suffix(".exe")
    subprocess.run([str(CC), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-fsanitize-trap=all", str(path), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
