"""Verify the actual by-ID preparation decision across predeclared writers."""
from pathlib import Path
import os, subprocess, tempfile
from bind_recipe_check import function
ROOT=Path(__file__).resolve().parents[1]
CC=Path(os.environ["CC"])
source=(ROOT/"runtime/vk_texture.c").read_text()
start=source.rindex("static const VkTexImage *texture_by_slot_locked(")
body=function(source[start:],"texture_by_slot_locked")
a=body.rindex("    uint64_t authority = rc_registry_authority_epoch")
b=body.index("    if (view)",a)
block=body[a:b]
prefix=r'''
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
#include <stddef.h>
typedef int VkTextureSampleStatus;
enum {VK_TEXTURE_SAMPLE_DEFERRED,VK_TEXTURE_SAMPLE_CANONICAL_REFUSED,VK_TEXTURE_SAMPLE_READY};
enum { SOURCE_REFUSAL_UPLOAD, SOURCE_REFUSAL_PERMISSION, RC_REGISTRY_UNSUPPORTED, RC_REGISTRY_BLOCKED };
typedef struct {int released,uploaded,up_retry,source_canonical,source_blocked;struct {int gpu_owned;} pub;
 uint64_t checked,checked_authority;uint64_t prepared,next;} Tex;
typedef struct {int cheld;uint64_t cepoch;} TexSlot;
static void source_note_refusal(Tex *e,int stage,int result){(void)e;(void)stage;(void)result;}
static uint64_t submit_epoch=1,position=2;
static struct { unsigned canonical_ready; } resource_bridge;
static int tex_deferred,force_deferred;
static unsigned round_checks,preparations,certificates,touches;
static void *rc_registry_runtime(void){return NULL;}
static uint64_t rc_registry_authority_epoch(void *r){(void)r;return 17;}
static int source_binding_ready(Tex *e){return e->checked==submit_epoch && position>=e->prepared && position<e->next;}
static int source_mapping_due(const Tex *e){(void)e;return 0;}
static int source_permission_current(Tex *e){return source_binding_ready(e);}
static int pool_deps_certificate(Tex *e){(void)e;certificates++;return 1;}
static void touch(Tex *e){(void)e;touches++;}
static void make_fresh_snap(Tex *e){
 preparations++;if(force_deferred){tex_deferred=1;return;}
 e->prepared=position;e->next=position+4;e->uploaded=1;
}
static void *resolve(Tex *e,TexSlot *s){
 VkTextureSampleStatus *status=NULL;
'''
tests=r'''
return e;
}
int main(void){
 Tex e={.uploaded=1,.checked=1,.checked_authority=17,.prepared=2,.next=4};
 TexSlot s={.cepoch=1};
 assert(resolve(&e,&s)==&e && !preparations && !certificates);
 position=4; // A previously declared producer is reached; the global authority value remains exactly17.
 assert(resolve(&e,&s)==&e && preparations==1 && !certificates && touches==1);
 assert(e.prepared==4 && e.next==8 && e.checked_authority==17);
 position=6;for(int i=0;i<100;i++)assert(resolve(&e,&s)==&e);
 assert(preparations==1 && !certificates); // No repeated work while the new actual preparation remains usable.
 position=8;force_deferred=1;
 assert(!resolve(&e,&s) && preparations==2 && e.prepared==4);
 force_deferred=tex_deferred=0;
 assert(resolve(&e,&s)==&e && preparations==3 && e.prepared==8);
 e.released=1;position=99;assert(resolve(&e,&s)==&e && preparations==3);
 assert(round_checks==3);
 puts("texture by-ID boundary: unchanged global epoch forces one actual preparation; certificates cannot skip it; retry and released lifetime passed");
}
'''
env=dict(os.environ,PATH=str(CC.parent)+os.pathsep+os.environ.get("PATH",""))
with tempfile.TemporaryDirectory(prefix="texture-boundary-",dir=ROOT/"build/test") as tmp:
 p=Path(tmp)/"boundary.c";p.write_text(prefix+block+tests);exe=p.with_suffix(".exe")
 subprocess.run([str(CC),"-std=gnu11","-O1","-Wall","-Wextra","-Werror","-fsanitize=undefined","-fsanitize-trap=all",str(p),"-o",str(exe)],env=env,check=True)
 subprocess.run([str(exe)],env=env,check=True)
