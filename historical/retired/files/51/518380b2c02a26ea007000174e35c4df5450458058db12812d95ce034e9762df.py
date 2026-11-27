"""Exercise production specialization image captures and final reflection agreement without Vulkan."""
from pathlib import Path
import os, re, subprocess, tempfile
from bind_recipe_check import function

ROOT=Path(__file__).resolve().parents[1]
CC=Path(os.environ['CC'])
source=(ROOT/'runtime/vk_exec_draw.c').read_text()
def extract(name):
    match=re.search(r'^static [^\n]*\b'+name+r'\([^;{]*\)\s*\{',source,re.M)
    assert match,name
    return function(source[match.start():],name)
prefix=r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
typedef uint64_t VkImageView;
typedef unsigned VkFormat;
#define VK_FORMAT_UNDEFINED 0
#define VK_NULL_HANDLE 0
#define VK_IMAGE_LAYOUT_GENERAL 1
#define GFX_RES_IMG 1
#define GFX_RES_TEX 2
#define NVN_HANDLE_TEX(h) ((int)(h))
#define RESOURCE_IMAGE_SCOPE(name,fence) (void)(fence)
typedef struct {unsigned type,format,exact,flags,count,pool;int slot;} GfxShaderRes;
typedef struct {const GfxShaderRes *r;int n,pool;} GfxShader;
typedef struct {uint8_t img_type[32],img_format[32];} GfxShaderAnswers;
typedef struct {unsigned format,set_format;} view_t;
typedef struct {uint64_t image,addr;unsigned skip,format,type,gone;} VkTexImage;
typedef struct {uint64_t imageView;unsigned imageLayout;} VkDescriptorImageInfo;
typedef struct {int narrowed;} EffectInputCapture;
typedef struct {const GfxShaderRes *resource;uint64_t handle,size;int stage,slot,written,has_view;view_t view;VkTexImage image;VkDescriptorImageInfo descriptor;} EffectImageCapture;
typedef struct {EffectImageCapture *images;uint32_t image_count;const GfxShader *shader[8];EffectInputCapture *capture[8];int gpa_unknown;void *commands;} EffectDeclaration;
typedef struct {uint64_t img[8][32],fence;void *dc,*prog;} VkExec;
static struct {unsigned revoked_inputs;} effect_stats;
static unsigned locks,reads,writes,views,opaque,order[16],norder,retired_views;
static int live=1;
static int result=1;
static VkTexImage selected={11,0x1000,0,4,3};
static int gfx_shader_resources(const GfxShader*s,int kind,const GfxShaderRes**r){static GfxShaderRes pool={.pool=1};*r=kind==GFX_RES_IMG?s->r:&pool;return kind==GFX_RES_IMG?s->n:s->pool;}
static int find_stage(void*a,void*b,int s,const uint8_t**ctl,const uint8_t**code,uint32_t*len){(void)a;(void)b;(void)s;*ctl=*code=NULL;*len=0;return 1;}
static void vk_texture_lock(void){assert(!locks);locks++;}
static void vk_texture_unlock(void){assert(locks==1);locks--;}
static int answers_for(VkExec*x,int s,const uint8_t*c,unsigned q,GfxShaderAnswers*a){(void)x;(void)s;(void)c;for(int i=0;i<32;i++)if(q&(1u<<i))a->img_type[i]=9;return 1;}
static int capture(int id,int exact,VkTexImage*i,view_t*v,int*hv,uint64_t*size,int written){assert(locks);(void)exact;order[norder++]=written;writes+=written;reads+=!written;if(result<1)return result;*i=selected;i->addr+=(uint64_t)(id-7)*0x1000;*v=(view_t){4,1};*hv=1;*size=64;return 1;}
static int vk_texture_effect_image(int id,int e,VkTexImage*i,view_t*v,int*h,uint64_t*z){return capture(id,e,i,v,h,z,1);}
static int vk_texture_effect_sample(int id,int e,VkTexImage*i,view_t*v,int*h,uint64_t*z){return capture(id,e,i,v,h,z,0);}
static int gfx_type_of(const VkTexImage*i,const view_t*v,int h){(void)v;(void)h;return i->type;}
static int int_view_format(unsigned f,VkFormat*out){if(out)*out=f;return f;}
static unsigned texel_bytes(unsigned f){return f;}
static int vk_texture_image_live_locked(const VkTexImage*i){assert(locks&&i->image);return live;}
static VkImageView get_view(VkExec*x,const VkTexImage*i,const view_t*v,int h,unsigned type,int storage){assert(locks&&storage);(void)x;(void)v;(void)h;(void)type;views++;retired_views+=i->gone;return i->image+100;}
static void fixed_require(void){} // Fixture stand-ins are already ready.
static unsigned res_view_type(unsigned t){return t;}
static unsigned dummy_index(unsigned t,int a){return t+(unsigned)a;}
static VkImageView storage_dummy(unsigned d,unsigned f){return 900+d+f;}
static void resource_effects_opaque(void*c){(void)c;opaque++;}
static void rt_fatal(const char*s){fputs(s,stderr);abort();}
'''
body='\n'.join(extract(n) for n in ('effect_stage_image_inputs','effect_stage_image_views','effect_validate_command_images'))
tests=r'''
int main(void){
 VkExec ex={.fence=1};ex.img[0][0]=7;ex.img[0][1]=8;
 GfxShaderRes r[2]={{.slot=0,.type=3},{.slot=1,.type=3,.flags=4}};
 GfxShader initial={r,2,0};EffectDeclaration d={0};GfxShaderAnswers a={0};
 assert(effect_stage_image_inputs(&d,&ex,0,&initial,1,&a)==1);
 assert(d.image_count==2&&order[0]==1&&order[1]==0&&reads==1&&writes==1&&views==0);
 assert(a.img_type[0]==3&&a.img_format[0]==4&&d.images[1].size==64);
 // Slot replacement after the capture cannot affect the selected physical view or specialization answers.
 selected.image=77;selected.type=6;ex.img[0][0]=9;
 assert(effect_stage_image_views(&d,&ex,0,&initial,0,1));
 assert(d.images[1].image.image==11&&d.images[1].descriptor.imageView==111&&a.img_type[0]==3);
 live=0;assert(effect_stage_image_views(&d,&ex,0,&initial,0,1)&&retired_views==2);live=1;
 // Final exact-level requirements and output inventories must agree with every retained record.
 d.images[1].image.skip=1;r[0].exact=1;assert(!effect_stage_image_views(&d,&ex,0,&initial,0,1));
 d.images[1].image.skip=0;r[0].exact=0;initial.n=1;assert(!effect_stage_image_views(&d,&ex,0,&initial,0,1));initial.n=2;
 r[1].flags=0;assert(!effect_stage_image_views(&d,&ex,0,&initial,0,1));r[1].flags=4;
 free(d.images);d=(EffectDeclaration){0};ex.img[0][0]=0;initial.n=1;
 assert(effect_stage_image_inputs(&d,&ex,0,&initial,1,&a)==1&&d.image_count==1&&!d.images[0].handle);
 ex.img[0][0]=7;assert(effect_stage_image_views(&d,&ex,0,&initial,0,1));
 assert(!d.images[0].image.image&&d.images[0].descriptor.imageView>=900);
 free(d.images);d=(EffectDeclaration){0};result=-1;
 assert(effect_stage_image_inputs(&d,&ex,0,&initial,1,&a)==-1&&!locks);
 free(d.images);d=(EffectDeclaration){0};result=1;initial.pool=1;
 assert(effect_stage_image_inputs(&d,&ex,0,&initial,1,&a)==-2&&!d.image_count);initial.pool=0;
 // A later-stage COW must revoke all forced stages, not just the readonly half of the command.
 EffectImageCapture pair[2]={{.image={11,0x1000},.size=64},{.written=1,.image={22,0x1020},.size=64}};
 EffectInputCapture inputs[2]={{1},{1}};d=(EffectDeclaration){.images=pair,.image_count=2,.shader={&initial,&initial},.capture={&inputs[0],&inputs[1]}};
 effect_validate_command_images(&d);assert(!d.image_count&&!d.shader[0]&&!d.shader[1]&&!inputs[0].narrowed&&!inputs[1].narrowed&&d.gpa_unknown&&opaque==1);
 d.image_count=2;d.gpa_unknown=0;pair[1].image.image=11;effect_validate_command_images(&d);assert(d.image_count==2&&!d.gpa_unknown&&opaque==1);
 pair[1].image.image=22;pair[1].image.addr=0x2000;effect_validate_command_images(&d);assert(d.image_count==2&&opaque==1);
 puts("shader image captures: exact answers, final reflection, dummy identity, ordered peers and cross-stage fallback passed");
}
'''
env=dict(os.environ,PATH=str(CC.parent)+os.pathsep+os.environ.get('PATH',''))
with tempfile.TemporaryDirectory(prefix='shader-image-capture-',dir=ROOT/'build/test') as tmp:
    p=Path(tmp)/'check.c';p.write_text(prefix+body+tests);exe=p.with_suffix('.exe')
    subprocess.run([str(CC),'-std=gnu11','-O1','-Wall','-Wextra','-Werror','-Wno-missing-field-initializers','-fsanitize=undefined','-fsanitize-trap=all',str(p),'-o',str(exe)],env=env,check=True)
    subprocess.run([str(exe)],env=env,check=True)
