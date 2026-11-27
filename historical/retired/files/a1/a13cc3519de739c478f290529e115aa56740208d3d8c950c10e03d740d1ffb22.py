"""Check actual effect-storage capture against mirror-selection and emitted-write ownership."""
from pathlib import Path
import os, re, subprocess, tempfile
from bind_recipe_check import function

ROOT = Path(__file__).resolve().parents[1]
CC = Path(os.environ["CC"])
source = (ROOT / "runtime/vk_exec_draw.c").read_text()
def extract(name):
    match = re.search(r"^static [^\n]*\b" + name + r"\([^;{]*\)\s*\{", source, re.M)
    assert match, name
    return function(source[match.start():], name)

prefix = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
typedef struct { uint64_t buffer,offset,range; } VkDescriptorBufferInfo;
typedef struct { uint64_t buffer,offset,avail; void *pool; } VkMemSpan;
typedef struct { uint64_t addr,size; } p_bind_buf;
typedef struct { uint32_t set,binding,cbuf_slot,count,flags; } GfxShaderRes;
typedef struct { uint32_t set,binding; uint64_t addr,size,authority_size; VkDescriptorBufferInfo descriptor; VkMemSpan span; int immutable,written; } EffectStorageCapture;
typedef enum {RC_EFFECT_GPA,RC_EFFECT_SSBO,RC_EFFECT_SSBO_WHOLE} RcEffectKind;
typedef struct {RcEffectKind kind; uint32_t set,binding; uint64_t begin,size;} RcEffectRange;
typedef struct { EffectStorageCapture *storage; uint32_t storage_count,storage_capacity; } EffectInputCapture;
typedef struct { EffectInputCapture *capture; } VkExec;
static struct { uint64_t ubo_max,sbo_align,sbo_max; } LIM={65536,16,65536};
static struct { uint64_t sbuf_align,storage_write_alignment; } vk_caps={16,16};
#define VK_GPA_CB_SLOT 64
#define MESHFB_CB_TASK 70
#define MESHFB_CB_LIST 73
static unsigned selections,notes,writes,drops;
static uint64_t selected=222;
static uint64_t expected_write=43;
static void limits_init(void){abort();}
static int effect_binding_address(EffectInputCapture*c,const GfxShaderRes*r,p_bind_buf*b){(void)c;(void)r;*b=(p_bind_buf){0x1003,40};return 1;}
static int vk_mem_resolve(uint64_t addr,uint64_t bytes,VkMemSpan*sp){assert(addr==0x1000&&bytes==1);*sp=(VkMemSpan){111,32,4096,(void*)1};return 1;}
static void choose(VkMemSpan*sp){assert(sp->buffer==111);selections++;sp->buffer=selected;}
#define VK_MEM_USE(sp) choose(&(sp))
static EffectInputCapture *effect_active_capture(VkExec*ex,int stage){assert(stage==2);return ex->capture;}
static void note_written(VkExec*ex,uint64_t addr,uint64_t size,const VkMemSpan*sp){(void)ex;assert(addr==0x1000&&size==expected_write&&sp->buffer==selected);notes++;}
static void vk_mem_gpu_wrote_shader(const VkMemSpan*sp,uint64_t size){assert(sp->buffer==selected&&size==expected_write);writes++;}
static void vk_usnap_drop(uint64_t addr,uint64_t size){assert(addr==0x1000&&size==expected_write);drops++;}
'''
body = "\n".join(extract(name) for name in (
    "effect_storage_find", "effect_storage_bind", "effect_storage_descriptor",
    "effect_storage_whole", "effect_output_ranges_valid"))
tests = r'''
int main(void){
 EffectInputCapture c={0};VkExec ex={&c};GfxShaderRes r={0,3,0,1,1};
 EffectStorageCapture*v=effect_storage_bind(&c,&r);
 assert(v&&v->descriptor.buffer==222&&v->span.buffer==222&&v->descriptor.offset==32&&v->descriptor.range==43);
 assert(effect_storage_bind(&c,&r)==v&&selections==1);
 VkDescriptorBufferInfo actual={0};assert(effect_storage_descriptor(&ex,2,&r,1,&actual));
 assert(actual.buffer==222&&notes==1&&writes==1&&drops==1);
 RcEffectRange range={RC_EFFECT_SSBO_WHOLE,0,3,0,0};
 assert(effect_output_ranges_valid(&c,&range,1)&&range.kind==RC_EFFECT_SSBO&&range.size==48);
 assert(v->authority_size==48&&v->descriptor.range==43);
 expected_write=48;assert(effect_storage_descriptor(&ex,2,&r,1,&actual));assert(actual.range==43);
 uint64_t extent=0;vk_caps.storage_write_alignment=0;assert(!effect_storage_whole(v,&extent));
 vk_caps.storage_write_alignment=16;v->span.avail=47;assert(!effect_storage_whole(v,&extent));v->span.avail=4096;
 v->descriptor.offset++;assert(!effect_storage_whole(v,&extent));v->descriptor.offset--;
 v->descriptor.buffer++;assert(!effect_storage_whole(v,&extent));v->descriptor.buffer--;
 v->written=0;assert(!effect_storage_whole(v,&extent));v->written=1;
 range=(RcEffectRange){RC_EFFECT_SSBO_WHOLE,0,4,0,0};assert(!effect_output_ranges_valid(&c,&range,1));
 GfxShaderRes gpa={0,4,VK_GPA_CB_SLOT,1,1};assert(!effect_storage_bind(&c,&gpa));
 range=(RcEffectRange){99,0,3,0,4};assert(!effect_output_ranges_valid(&c,&range,1));
 c.storage[1]=(EffectStorageCapture){.addr=0x102e,.descriptor={.range=4},.immutable=1};c.storage_count=2;
 range=(RcEffectRange){RC_EFFECT_SSBO_WHOLE,0,3,0,0};assert(!effect_output_ranges_valid(&c,&range,1));
 free(c.storage);c=(EffectInputCapture){0};selected=111;
 v=effect_storage_bind(&c,&r);assert(v&&v->descriptor.buffer==111&&v->span.buffer==111);
 free(c.storage);
 puts("effect storage: selected mirror/import preserved in exact descriptor and write-completion span");
}
'''
env = dict(os.environ, PATH=str(CC.parent) + os.pathsep + os.environ.get("PATH", ""))
with tempfile.TemporaryDirectory(prefix="effect-storage-", dir=ROOT / "build/test") as tmp:
    path = Path(tmp) / "check.c"
    path.write_text(prefix + body + tests)
    exe = path.with_suffix(".exe")
    subprocess.run([str(CC), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-fsanitize-trap=all", str(path), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
