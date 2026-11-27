"""Exercise captured attachment values and per-draw notifications from production helpers."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pass_end_lock_check import function

ROOT = Path(__file__).resolve().parents[1]
CC = Path(os.environ["CC"])
source = (ROOT / "runtime/vk_exec.c").read_text()
header = (ROOT / "runtime/vk_exec.h").read_text()
end = header.index("} VkExecTargetBinding;") + len("} VkExecTargetBinding;")
binding_type = header[header.rfind("typedef struct {", 0, end):end]
begin = function(source, "vk_exec_pass_begin")
tail = begin[begin.index("    vkCmdBeginRendering("):begin.index("    vk_exec_frame.passes++;")]
reset = begin[begin.index("    resource_targets_forget(ex);"):].splitlines()[0]
fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#include "resource_core_registry.c"
typedef uint64_t VkImage;
typedef struct {VkImage image;uint64_t addr;} VkTexImage;
typedef struct {struct {uint64_t size;} L;} tex_t;
typedef struct {VkImage image;VkTexImage *img;tex_t *tex;} VkExecTarget;
''' + binding_type + r'''
typedef struct {int in_pass;unsigned pass_ncolor;uint64_t cb;VkExecTarget color[8],depth;
 VkExecTargetBinding target_bindings[9];uint32_t target_binding_mask;} VkExec;
static RcRegistry *registry;
static RcRegistryImageBinding owners[32];
static unsigned queries,begin_calls,storage_calls,prepare_calls,written_calls,owned_calls,stale_owned,unknown_owned;
static unsigned mapped_writes;
static uint64_t refused_image,uncovered_image;
static struct {uint64_t image,addr,size;RcRegistryWrite hold;} effects[32];
static void vk_texture_image_write_prepare(VkImage image,uint64_t addr,uint64_t size){assert(image&&addr&&size);}
static void resource_image_written(uint64_t image,uint64_t addr){assert(image&&addr);}
static void vk_texture_storage_written(uint64_t image,uint64_t addr){
 assert(begin_calls&&image<32);storage_calls++;
 if(!owners[image].hold.id){
  owners[image].image=image;
  assert(rc_registry_hold_begin(registry,(RcSourceRange){1,addr,64},RC_REGISTRY_IMAGE,&owners[image].hold)==RC_REGISTRY_OK);
  assert(rc_registry_image_hold_bind(registry,owners[image].hold,image)==RC_REGISTRY_OK);
 }
}
static int vk_texture_image_binding(uint64_t image,uint64_t addr,uint64_t size,RcRegistryImageBinding *out,
                                    RcRegistryImageWriteExtent **extents,uint32_t *count){
 queries++;assert(image<32);
 *extents=malloc(sizeof **extents);assert(*extents);
 **extents=(RcRegistryImageWriteExtent){{addr,image+100,{image+200,0,size}},owners[image].hold};
 *count=1;
 if(image==refused_image||!owners[image].hold.id)return 0;
 *out=owners[image];return 1;
}
static void vkCmdBeginRendering(uint64_t cb,const int *ri){assert(cb&&ri);begin_calls++;}
static int resource_effects_image_prepare(uint64_t image,uint64_t addr,uint64_t size){
 assert(prepare_calls<32);effects[prepare_calls].image=image;effects[prepare_calls].addr=addr;
 effects[prepare_calls].size=size;prepare_calls++;return image!=uncovered_image;
}
static void resource_effects_image_written(uint64_t image,uint64_t addr){
 assert(prepare_calls&&effects[prepare_calls-1].image==image&&effects[prepare_calls-1].addr==addr);written_calls++;
}
static void resource_effects_image_owned(uint64_t image,uint64_t addr,RcRegistryWrite hold){
 assert(prepare_calls&&effects[prepare_calls-1].image==image&&effects[prepare_calls-1].addr==addr);
 effects[prepare_calls-1].hold=hold;owned_calls++;
 if(!hold.id)unknown_owned++;
 else if(!rc_registry_image_binding_current(registry,(RcRegistryImageBinding){image,hold}))stale_owned++;
}
static void resource_effects_image_record_extents(uint64_t image,const RcRegistryImageWriteExtent *extents,uint32_t count){
 assert(count==1 && extents && extents->interval.range.size==64);
 assert(extents->interval.mapping==image+100 && extents->interval.range.backing==image+200);
 assert(extents->interval.address==(image==11?100:image==13?300:400));
 mapped_writes++;
}
''' + "\n".join(function(source, name) for name in
               ("resource_target_prepare", "resource_target_written", "resource_target_capture",
                "resource_targets_forget", "vk_exec_targets_written")) + r'''
static void begin_targets(VkExec *ex,int tonemap){
 int ri=0;
''' + reset + "\n" + tail + r'''
 ex->in_pass=1;
}
int main(void){
 registry=rc_registry_create((RcRegistryConfig){8,16,2});assert(registry);
 VkTexImage images[4]={{11,100},{12,200},{13,300},{14,400}};tex_t texture={{64}};
 VkExec ex={.pass_ncolor=4,.cb=1};
 ex.color[0]=(VkExecTarget){11,&images[0],&texture};
 ex.color[1]=(VkExecTarget){22,&images[1],&texture}; // Native stand-in, never the guest image.
 ex.color[2]=(VkExecTarget){23,NULL,NULL};
 ex.color[3]=(VkExecTarget){14,&images[3],&texture};
 ex.depth=(VkExecTarget){13,&images[2],&texture};refused_image=14;
 resource_target_capture(&ex,0,&ex.color[0]);assert(ex.target_binding_mask==1&&!ex.target_bindings[0].binding.hold.id);
 begin_targets(&ex,0);assert(ex.target_binding_mask==0x109&&storage_calls==3);
 assert(ex.target_bindings[0].binding.image==11&&ex.target_bindings[8].binding.image==13);
 assert(ex.target_bindings[3].binding.image==14&&!ex.target_bindings[3].binding.hold.id);
 unsigned queries_before=queries;RcRegistryWrite captured=ex.target_bindings[0].binding.hold;
 // Later metadata changes cannot retarget notifications from an already selected/retained attachment.
 images[0]=(VkTexImage){21,900};texture.L.size=4096;ex.color[0].image=21;
 ex.in_pass=0;vk_exec_targets_written(&ex);assert(!prepare_calls);
 ex.in_pass=1;vk_exec_targets_written(&ex);vk_exec_targets_written(&ex);
 assert(queries==queries_before&&prepare_calls==6&&written_calls==6&&owned_calls==6&&unknown_owned==2);
 assert(mapped_writes==6);
 const uint64_t expected_image[3]={11,14,13},expected_addr[3]={100,400,300};
 for(unsigned i=0;i<6;i++){
  assert(effects[i].image==expected_image[i%3]&&effects[i].addr==expected_addr[i%3]&&effects[i].size==64);
  if(!(i%3))assert(effects[i].hold.id==captured.id&&effects[i].hold.index==captured.index);
  if(i%3==1)assert(!effects[i].hold.id);
 }
 uncovered_image=13;vk_exec_targets_written(&ex);
 assert(prepare_calls==9&&written_calls==8&&owned_calls==8);
 assert(mapped_writes==9); // GPU-only/canonical records survive refusal of the raw declaration.
 // A later hold retirement does not rewrite the captured value. The actual effect owner must reject it.
 assert(rc_registry_hold_release(registry,captured,1)==RC_REGISTRY_OK);
 vk_exec_targets_written(&ex);assert(stale_owned==1&&effects[9].hold.id==captured.id);
 // A private tonemap pass resets prior captured guest targets and emits no guest notifications.
 unsigned old_storage=storage_calls;begin_targets(&ex,1);
 assert(!ex.target_binding_mask&&storage_calls==old_storage);unsigned old_prepare=prepare_calls;
 vk_exec_targets_written(&ex);assert(prepare_calls==old_prepare&&queries==queries_before&&mapped_writes==12);
 rc_registry_destroy(registry);
 puts("target binding: production pass capture preserves exact values, stand-ins and per-draw ownership boundaries");
}
'''
env = dict(os.environ, PATH=str(CC.parent) + os.pathsep + os.environ.get("PATH", ""))
with tempfile.TemporaryDirectory(prefix="target-binding-", dir=ROOT / "build/test") as tmp:
    path = Path(tmp) / "check.c"
    path.write_text(fixture)
    exe = path.with_suffix(".exe")
    subprocess.run([str(CC), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function", "-fsanitize=undefined", "-fsanitize-trap=all",
                    "-I", str(ROOT / "runtime"), str(path), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
