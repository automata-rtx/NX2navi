
"""Check vendor pass selection and its shared side-effect-free preview."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

from bind_recipe_check import function

ROOT = Path.cwd()
SOURCE = ROOT / "runtime/vk_dlaa.c"
text = SOURCE.read_text(encoding="utf-8")
classify = text[text.index("static int dlaa_deferred;"):text.index("// NX2NAVI_DLSS, read at each present")]

def extract(name):
    found = re.search(r"^[a-zA-Z_][a-zA-Z_0-9 *]*[ *]" + name + r"\([^;{]*\)\s*\{", text, re.M)
    assert found, name
    return function(text[found.start():], name)

PREAMBLE = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef unsigned VkFormat, VkImage;
typedef struct {uint32_t width,height;} VkExtent2D;
typedef struct {unsigned width;} VkTexImage;
typedef struct {
    VkImage image;
    VkFormat format;
    unsigned width,height,level,base_layer,samples,is3d;
    const VkTexImage *img;
} VkExecTarget;
typedef struct {VkExecTarget color[8],depth;uint32_t pass_ncolor,pass_w,pass_layers;} VkExecGraphicsPassShape;
typedef struct {
    struct {struct {unsigned dt,dw;} ds;struct {unsigned blend_en;} color;} pipe;
    VkExecTarget color[8],depth;
    uint32_t pass_ncolor,pass_w,pass_layers;
} VkExec;
typedef struct {int live; VkExtent2D size;} DlaaPostImages;
typedef struct {
    VkImage target;
    struct {uint64_t view;} coverage;
    uint64_t turn;
} VkDlaaHudSource;
typedef struct {unsigned ow,oh,out,out_view;} Size;
enum {
    VK_FORMAT_B10G11R11_UFLOAT_PACK32 = 1, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT,
    VK_FORMAT_R8G8B8A8_UNORM, SRGB,
    VK_DLAA_GRAPHICS_PASS_HOOK = 1 << 0,
    VK_DLAA_GRAPHICS_PASS_TONEMAP = 1 << 1,
    VK_DLAA_GRAPHICS_PASS_HUD = 1 << 2,
    VK_DLAA_GRAPHICS_PASS_OBSERVE = 1 << 3,
    DLAA_SCENE_MIN_W = 320,
};
static struct {
    int early,done,gbuf,armed,ids_ok,ended,up,share_off,debug_image,shape_logged;
    unsigned composite,presents;
    VkExecTarget color,depth,ids;
    Size *last,*swap_size;
} D;
static struct {unsigned second,second_img,one_n,one_w,one_h,one_fmt;} F;
static struct {DlaaPostImages *frame;} post;
static struct {VkDlaaHudSource *open;} hud_sources;
static const VkTexImage *vk_dlaa_swap_img;
static unsigned vk_dlaa_swap_view,vk_dlaa_swap_output;
static int active=1, before_bloom=1, fsr, input_match, output_known;
static unsigned turns, masks, evals, post_creates, size_reads;
static double scale=0.5;

static int dl_active(void){return active;}
static int use_fsr(void){return fsr;}
static double wide_dlss_share(void){return scale;}
static int output_target(VkFormat f){return f==SRGB;}
static int samples_scene(const VkExec *ex,int bloom){assert(ex&&(bloom==0||bloom==1));return input_match;}
static int post_current(const DlaaPostImages *images){return images&&images->live;}
static int res_output_size_current(unsigned size[2]){
    if(!output_known)return 0;
    size[0]=2560;size[1]=1440;
    return 1;
}
static void res_sizes(unsigned size[2],unsigned scene[2]){
    size_reads++;
    size[0]=2560;size[1]=1440;scene[0]=1280;scene[1]=720;
}
static void rt_log(const char *fmt,...){assert(fmt);}
static void vk_exec_hook_turn(void){turns++;}
static void mask_snapshot(VkExec *ex){assert(ex);masks++;}
static int evaluate(VkExec *ex,const VkExecTarget *dst,const void *effects,int early){
    assert(ex&&!effects); assert(!early||!dst); evals++;return 1;
}
static int post_images(VkExec *ex,VkExtent2D size){
    assert(ex&&size.width&&size.height);post_creates++;return 1;
}
'''

TESTS = r'''
static VkExecTarget target(unsigned image,VkFormat format,unsigned w,unsigned h){
    return (VkExecTarget){.image=image,.format=format,.width=w,.height=h,.samples=1};
}
static uint32_t classify(VkExec *ex,VkExecGraphicsPassShape shape) {
    unsigned char state[sizeof D], stats[sizeof F];
    memcpy(state,&D,sizeof state);
    memcpy(stats,&F,sizeof stats);
    unsigned reads=size_reads, before_turn=turns, before_masks=masks, before_evals=evals, before_posts=post_creates;
    uint32_t work=vk_dlaa_graphics_pass_work(ex,&shape);
    assert(!memcmp(state,&D,sizeof state)&&!memcmp(stats,&F,sizeof stats));
    assert(size_reads==reads&&turns==before_turn&&masks==before_masks&&evals==before_evals&&post_creates==before_posts);
    return work;
}
int main(void){
    VkExec ex={.pass_ncolor=1,.pass_w=1280,.pass_layers=1};
    ex.color[0]=target(2,VK_FORMAT_B10G11R11_UFLOAT_PACK32,1280,720);
    VkExecGraphicsPassShape shape={.pass_ncolor=1,.pass_w=1280,.pass_layers=1,.color={ex.color[0]}};
    // Actual Field op521 shape with NGX active and no frame armed.
    assert(classify(&ex,shape)==0);
    vk_dlaa_pass(&ex);
    assert(!D.armed&&!turns&&!masks&&!evals);

    shape.depth=target(3,VK_FORMAT_D32_SFLOAT,1280,720);
    assert(classify(&ex,shape)==VK_DLAA_GRAPHICS_PASS_OBSERVE);
    ex.depth=shape.depth;
    vk_dlaa_pass(&ex);
    assert(D.armed&&D.depth.image==3&&D.color.image==2&&masks==1);
    shape.pass_ncolor=3;
    assert(classify(&ex,shape)==VK_DLAA_GRAPHICS_PASS_OBSERVE);
    shape.depth=target(4,VK_FORMAT_D32_SFLOAT,640,360);
    assert(classify(&ex,shape)==0);
    shape.depth=(VkExecTarget){0};
    shape.color[0]=shape.color[1]=target(5,VK_FORMAT_B10G11R11_UFLOAT_PACK32,640,360);
    shape.pass_ncolor=2;
    assert(classify(&ex,shape)==0);
    input_match=1;
    assert(classify(&ex,shape)==VK_DLAA_GRAPHICS_PASS_HOOK);
    shape.pass_ncolor=1;
    shape.color[0]=target(6,SRGB,2560,1440);
    assert(classify(&ex,shape)==VK_DLAA_GRAPHICS_PASS_HOOK);
    shape.color[0].height=2560;
    assert(classify(&ex,shape)==0);  // Unrelated square map.
    shape.color[0]=target(7,VK_FORMAT_B10G11R11_UFLOAT_PACK32,1280,720);
    assert(classify(&ex,shape)==0);
    scale=1;
    assert(classify(&ex,shape)==VK_DLAA_GRAPHICS_PASS_HOOK);
    ex.color[0]=shape.color[0];ex.depth=shape.depth;
    vk_dlaa_pass(&ex);
    assert(D.done&&D.ended&&D.up&&evals==1&&turns==1);

    VkTexImage swap={1280};
    Size last={2560,1440,4,5};
    DlaaPostImages post_group={1,{2560,1440}};
    VkDlaaHudSource hud={.target=7,.coverage={12},.turn=4};
    vk_dlaa_swap_img=&swap;
    post.frame=&post_group; D.last=&last; D.composite=7; D.presents=4;
    hud_sources.open=&hud;
    shape.depth=D.depth;
    assert(classify(&ex,shape)==(VK_DLAA_GRAPHICS_PASS_TONEMAP|VK_DLAA_GRAPHICS_PASS_HUD));
    ex.pipe.ds.dw=1;
    assert(classify(&ex,shape)==VK_DLAA_GRAPHICS_PASS_HUD);
    shape.color[0].level=1;
    assert(classify(&ex,shape)==0);
    ex.pipe.ds.dw=0;
    shape.color[0].image=8;
    assert(classify(&ex,shape)==0); // Globals remain live, this pass cannot select their actual image.

    assert(!vk_dlaa_swap_view&&!vk_dlaa_swap_output);
    D.done=0;D.ended=1;D.gbuf=0;
    D.composite=0;dlaa_deferred=1;
    shape.depth=(VkExecTarget){0};
    shape.color[0]=target(9,VK_FORMAT_B10G11R11_UFLOAT_PACK32,2560,1440);
    assert(classify(&ex,shape)==VK_DLAA_GRAPHICS_PASS_HOOK);
    output_known=1;
    assert(classify(&ex,shape)==VK_DLAA_GRAPHICS_PASS_HOOK);
    shape.color[0].width++;
    assert(classify(&ex,shape)==0);
    puts("vendor pass work: exact target and temporal shape, shared hook action, and read-only prediction passed");
}
'''

cc = Path(os.environ["CC"])
env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
with tempfile.TemporaryDirectory(prefix="temporal-pass-work-") as directory:
    source = Path(directory) / "check.c"
    binary = source.with_suffix(".exe")
    source.write_text("\n".join((PREAMBLE, extract("scene_color"), extract("hud_attachment_target"),
        extract("dlaa_tonemap_targets"), classify, TESTS)), encoding="utf-8")
    subprocess.run([str(cc), "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=undefined", "-fsanitize-trap=all", str(source), "-o", str(binary)], env=env, check=True)
    subprocess.run([str(binary)], env=env, check=True)
