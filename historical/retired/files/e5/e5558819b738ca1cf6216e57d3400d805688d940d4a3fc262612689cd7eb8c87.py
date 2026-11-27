"""Check the production derived-image version, layer, recording and retirement policy."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from check_content import GENERATED_MARKER

SOURCE = (ROOT / "runtime/vk_texture.c").read_text()


def function(name):
    match = re.search(r"^(?:static )?[^\n]*\b" + name + r"\([^;]*?\)\s*\{", SOURCE, re.M)
    if not match:
        raise RuntimeError(name)
    begin = SOURCE.index("{", match.start())
    depth, end = 1, begin + 1
    while depth:
        depth += (SOURCE[end] == "{") - (SOURCE[end] == "}")
        end += 1
    return SOURCE[match.start():end]


PREFIX = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "resource_core_registry.h"
typedef uint64_t VkImage,VmaAllocation,VkCommandBuffer;
typedef struct { uint64_t image,addr; uint32_t format,type,view_type,samples,width,height,depth,levels,layers,
    aspect,usage,bound,block_views,fb_usage,fb_learned,gone,gpu_owned; } VkTexImage;
typedef struct {uint32_t width,height,depth;} Extent;
typedef struct {int32_t x,y,z;} Offset;
typedef struct {uint32_t aspectMask,mipLevel,baseArrayLayer,layerCount;} Subresource;
typedef struct {uint32_t aspectMask,baseMipLevel,levelCount,baseArrayLayer,layerCount;} SubRange;
typedef struct {int sType,imageType;uint32_t format;Extent extent;uint32_t mipLevels,arrayLayers,samples,tiling,usage,initialLayout;} VkImageCreateInfo;
typedef struct {int usage;} VmaAllocationCreateInfo;
typedef struct {int sType;uint64_t srcStageMask,dstStageMask,srcAccessMask,dstAccessMask;
 int oldLayout,newLayout;uint32_t srcQueueFamilyIndex,dstQueueFamilyIndex;VkImage image;SubRange subresourceRange;} VkImageMemoryBarrier2;
typedef struct {int sType;uint32_t imageMemoryBarrierCount;const VkImageMemoryBarrier2*pImageMemoryBarriers;} VkDependencyInfo;
typedef struct {Subresource srcSubresource;Offset srcOffset;Subresource dstSubresource;Offset dstOffset;Extent extent;} VkImageCopy;
enum {VK_IMAGE_TYPE_2D=2,VK_IMAGE_TYPE_3D=3,VK_IMAGE_VIEW_TYPE_3D=3,VK_IMAGE_ASPECT_COLOR_BIT=1,
 VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO=1,VK_SAMPLE_COUNT_1_BIT=1,VK_IMAGE_TILING_OPTIMAL=1,
 VK_IMAGE_USAGE_SAMPLED_BIT=1,VK_IMAGE_USAGE_TRANSFER_DST_BIT=2,VK_IMAGE_LAYOUT_UNDEFINED=0,
 VK_IMAGE_LAYOUT_GENERAL=1,VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE=1,VK_SUCCESS=0,
 VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2=2,VK_PIPELINE_STAGE_2_NONE=0,VK_PIPELINE_STAGE_2_COPY_BIT=1,
 VK_ACCESS_2_TRANSFER_READ_BIT=1,VK_ACCESS_2_TRANSFER_WRITE_BIT=2,VK_QUEUE_FAMILY_IGNORED=~0u,
 VK_REMAINING_MIP_LEVELS=~0u,VK_STRUCTURE_TYPE_DEPENDENCY_INFO=3};
#define VK_NULL_HANDLE 0
#define FLAT3D_MAX (1024u*1024u)
#define ALL_RW 8,16
/* Production owner declaration. */
typedef struct Tex {VkTexImage pub;struct {uint64_t addr;} key;uint64_t content_revision;
 uint32_t n_up,material_writable;int storage;TextureFlat3D *flat3d;struct Tex *next_at;} Tex;
static int by_addr,tex_deferred,turn_due,fail_allocation,context;
static Tex *owner;
static volatile int32_t n_flat3d;
static RcRegistryPosition position={1,2};
static uint64_t next_image=100,expected_cb=77,scene=1,completed;
static unsigned allocations,copies,barriers,generation,purges,retired_images,retired_nodes,destructions;
static VkImage last_source,last_destination;
static uint32_t last_layer,last_mips;
static struct {TextureFlat3D *node;uint64_t scene;} retired[64];
static void *nvn_hm_get(const int *map,const uint64_t *address){assert(map==&by_addr);return owner&&owner->pub.addr==*address?owner:NULL;}
static int from_storage(const Tex *e){return e->storage;}
static int format_compressed(unsigned f){return f==99;}
static int rt_knob(const char*n,const char*d){(void)n;(void)d;return 1;}
static RcRegistryPosition vk_exec_resource_position(void){return position;}
static int vk_exec_turn_due(void){return turn_due;}
static void *vk_ctx(void){return &context;}
static void rt_fatal(const char*s){fputs(s,stderr);abort();}
static void log_limited(volatile int32_t*n,const char*s,...){(void)n;(void)s;}
static void tex_gen_bump(uint64_t address){assert(address==owner->pub.addr);generation++;}
static int texture_image_allocate(void*c,const VkImageCreateInfo*ci,const VmaAllocationCreateInfo*ai,
 VkImage*out,VmaAllocation*allocation,int required,const char*reason,void*extra){
 (void)required;(void)reason;(void)extra;assert(c==&context&&ai->usage==VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE);
 assert(ci->imageType==VK_IMAGE_TYPE_3D&&ci->extent.depth==1&&ci->arrayLayers==1&&ci->mipLevels==3);
 allocations++;if(fail_allocation)return -1;*out=++next_image;*allocation=*out;return VK_SUCCESS;
}
static void vkCmdPipelineBarrier2(VkCommandBuffer cb,const VkDependencyInfo*di){
 assert(cb==expected_cb&&di->imageMemoryBarrierCount==1&&di->pImageMemoryBarriers->oldLayout==VK_IMAGE_LAYOUT_UNDEFINED);barriers++;
}
static void barrier(VkCommandBuffer cb,int a,int b,int c,int d){(void)a;(void)b;(void)c;(void)d;assert(cb==expected_cb);barriers++;}
static void vkCmdCopyImage(VkCommandBuffer cb,VkImage source,int sl,VkImage destination,int dl,
 uint32_t count,const VkImageCopy*regions){
 assert(cb==expected_cb&&sl==VK_IMAGE_LAYOUT_GENERAL&&dl==VK_IMAGE_LAYOUT_GENERAL&&source!=destination);
 assert(count==3);for(uint32_t i=0;i<count;i++){
 assert(regions[i].srcSubresource.mipLevel==i&&regions[i].srcSubresource.baseArrayLayer==regions[0].srcSubresource.baseArrayLayer);
 assert(regions[i].dstSubresource.mipLevel==i&&!regions[i].dstSubresource.baseArrayLayer&&regions[i].extent.depth==1);
 assert(regions[i].extent.width==(32u>>i)&&regions[i].extent.height==(16u>>i));}
 copies++;last_source=source;last_destination=destination;last_layer=regions[0].srcSubresource.baseArrayLayer;last_mips=count;
}
static void vk_exec_image_gone(VkImage image){assert(image>100);purges++;}
static void vk_defer_image(VkImage image,VmaAllocation allocation){assert(image==allocation);retired_images++;}
static void vk_defer_free(void*pointer){
 TextureFlat3D*copy=pointer;assert(copy->image.gone);retired[retired_nodes++]=(typeof(retired[0])){copy,scene};
}
static void complete(uint64_t fence){
 completed=fence;for(unsigned i=0;i<retired_nodes;i++)if(retired[i].node&&retired[i].scene<=completed){free(retired[i].node);retired[i].node=NULL;destructions++;}
}
'''

TESTS = r'''
static unsigned count_nodes(Tex *e){unsigned count=0;for(TextureFlat3D*p=e->flat3d;p;p=p->next)count++;return count;}
int main(void){
 Tex source={.pub={.image=7,.addr=1000,.format=1,.type=VK_IMAGE_TYPE_2D,.samples=1,.width=32,.height=16,
 .depth=1,.levels=3,.layers=2,.aspect=VK_IMAGE_ASPECT_COLOR_BIT},.key.addr=1000,.storage=1,.n_up=1};
 owner=&source;VkTexImage captured=source.pub; // Not a Tex pointer; resolve ownership by exact address+image.
 assert(!vk_texture_flat3d_locked(&captured,0,0,0)&&!tex_deferred&&!allocations);
 assert(!vk_texture_flat3d_locked(&captured,0,0,2)&&tex_deferred&&!allocations);tex_deferred=0;
 const VkTexImage *a=vk_texture_flat3d_locked(&captured,0,expected_cb,1);assert(a&&a->image!=7&&copies==1&&barriers==3);
 assert(last_source==7&&last_destination==a->image&&last_layer==0&&last_mips==3&&generation==1);
 assert(a->type==VK_IMAGE_TYPE_3D&&a->layers==1&&a->depth==1&&!a->gone);
 assert(vk_texture_flat3d_locked(&captured,0,0,1)==a&&copies==1);
 const VkTexImage *b=vk_texture_flat3d_locked(&captured,1,expected_cb,1);assert(b&&b!=a&&last_layer==1&&count_nodes(&source)==2);
 position.ordinal=4;assert(vk_texture_flat3d_locked(&captured,0,0,2)==a&&!retired_nodes); // Stable CPU version spans operations.
 source.n_up++;assert(!vk_texture_flat3d_locked(&captured,0,0,0)&&!tex_deferred);
 fail_allocation=1;assert(!vk_texture_flat3d_locked(&captured,0,expected_cb,1)&&tex_deferred&&!retired_nodes&&!a->gone);
 fail_allocation=tex_deferred=0;scene=2;
 const VkTexImage *a2=vk_texture_flat3d_locked(&captured,0,expected_cb,1);
 assert(a2!=a&&a->gone&&retired_nodes==1&&purges==1&&retired_images==1&&!destructions&&count_nodes(&source)==2);
 complete(1);assert(!destructions&&a->image>100);complete(2);assert(destructions==1);
 // Opening the consuming pass announces its first GPU write after the preflight CPU snapshot.
 source.pub.gpu_owned=1;source.content_revision=1;
 assert(vk_texture_flat3d_locked(&captured,0,0,1)==a2);
 assert(!vk_texture_flat3d_locked(&captured,0,0,2)&&tex_deferred);tex_deferred=0;
 const VkTexImage *gpu=vk_texture_flat3d_locked(&captured,0,expected_cb,1);assert(gpu!=a2&&source.flat3d->ordered);
 source.content_revision++;assert(vk_texture_flat3d_locked(&captured,0,0,1)==gpu); // Pass-begin notification only.
 assert(!vk_texture_flat3d_locked(&captured,0,0,2)&&tex_deferred);tex_deferred=0;
 const VkTexImage *written=vk_texture_flat3d_locked(&captured,0,expected_cb,1);assert(written!=gpu); // Next internal dispatch re-preflights.
 position.ordinal=6;assert(!vk_texture_flat3d_locked(&captured,0,0,1)&&tex_deferred);tex_deferred=0;
 unsigned before=copies;turn_due=1;assert(!vk_texture_flat3d_locked(&captured,0,expected_cb,1)&&tex_deferred&&copies==before);
 turn_due=tex_deferred=0;const VkTexImage *later=vk_texture_flat3d_locked(&captured,0,expected_cb,1);assert(later!=written);
 // Storage writes keep legacy gpu_owned false but still require an operation-scoped derivative.
 source.pub.gpu_owned=0;source.material_writable=1;source.content_revision++;
 const VkTexImage *storage=vk_texture_flat3d_locked(&captured,1,expected_cb,1);assert(storage!=b&&source.flat3d->next->ordered);
 position.ordinal=8;assert(!vk_texture_flat3d_locked(&captured,1,0,2)&&tex_deferred);tex_deferred=0;
 // Replaced physical source cannot be mistaken for the captured value at the same address.
 source.pub.image=8;assert(!vk_texture_flat3d_locked(&captured,0,expected_cb,1)&&!tex_deferred);
 captured=source.pub;assert(vk_texture_flat3d_locked(&captured,0,expected_cb,1)&&last_source==8);
 captured.type=VK_IMAGE_TYPE_3D;assert(!vk_texture_flat3d_locked(&captured,0,0,2)&&!tex_deferred);
 captured=source.pub;assert(!vk_texture_flat3d_locked(&captured,2,0,2)&&!tex_deferred);
 captured.format=99;assert(!vk_texture_flat3d_locked(&captured,0,0,2)&&!tex_deferred);
 // The actual image_texels tail changes the version only if a copy or ASTC decode was recorded.
 uint64_t revision=source.content_revision;
 texels_write_version(&source,1,0);assert(source.content_revision==revision);
 texels_write_version(&source,1,-1);assert(source.content_revision==revision);
 texels_write_version(&source,1,1);assert(source.content_revision==revision+1);
 texels_write_version(&source,0,0);assert(source.content_revision==revision+2);
 while(source.flat3d){TextureFlat3D*p=source.flat3d;source.flat3d=p->next;flat3d_retire(p);}
 complete(scene);assert(destructions==retired_nodes&&retired_images==retired_nodes&&purges==retired_nodes);
 puts("flat3d: exact owner, immutable versions/layers, scene recording, strict preflight, failed replacement and deferred lifetime passed");
}
'''


def main():
    start = SOURCE.index("typedef struct TextureFlat3D {")
    owner = SOURCE[start:SOURCE.index("} TextureFlat3D;", start) + len("} TextureFlat3D;")]
    prefix = PREFIX.replace("/* Production owner declaration. */", owner)
    body = "\n".join(function(name) for name in ("flat3d_retire", "flat3d_current", "vk_texture_flat3d_locked"))
    # Every actual image writer must distinguish versions even when the scene fence is unchanged.
    for name in ("gpu_written_prepared", "vk_texture_storage_bound_locked"):
        assert "++e->content_revision" in function(name), name
    texels = function("image_texels")
    start = texels.index("    if (!agpu || done > 0) {")
    end = texels.index("\n    }", start) + len("\n    }")
    assert texels.index("vkCmdCopyBufferToImage") < start < texels.index("vk_upload_end()")
    version = ("static void resource_image_written(uint64_t image,uint64_t addr){(void)image;(void)addr;}\n"
               "static void texels_write_version(Tex *e,int agpu,int done){\n" + texels[start:end] + "\n}\n")
    cc = Path(os.environ.get("CC", "C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"))
    env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
    work = ROOT / "build/test"
    work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="flat3d-lifetime-", dir=work) as directory:
        code = Path(directory) / "check.c"
        marker = GENERATED_MARKER.decode() if isinstance(GENERATED_MARKER, bytes) else GENERATED_MARKER
        code.write_text("// " + marker + "\n" + prefix + body + version + TESTS)
        exe = code.with_suffix(".exe")
        subprocess.run([str(cc), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                        "-fsanitize-trap=all", "-I", str(ROOT / "runtime"), str(code), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
