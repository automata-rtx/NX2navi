"""Exercise the texture consumer of an exact mixed native image and buffer snapshot."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

from bind_recipe_check import function

PREFIX = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_TEXTURE_ALIAS_MAX_BYTES (64u * 1024u * 1024u)
#define VK_TEXTURE_ALIAS_MAX_PLANES 4
#define VK_IMAGE_LAYOUT_GENERAL 1
#define VK_PIPELINE_STAGE_2_COPY_BIT 2
#define VK_PIPELINE_STAGE_2_HOST_BIT 4
#define VK_ACCESS_2_TRANSFER_READ_BIT 8
#define VK_ACCESS_2_TRANSFER_WRITE_BIT 16
#define VK_ACCESS_2_HOST_READ_BIT 32
#define ALL_RW 64,128

typedef uintptr_t VkImage, VkBuffer, VkCommandBuffer;
typedef uint64_t VkDeviceSize;
typedef struct {VkDeviceSize srcOffset,dstOffset,size;} VkBufferCopy;
typedef struct {VkDeviceSize bufferOffset;} VkBufferImageCopy;
typedef struct {uint64_t scene,ordinal;} RcRegistryPosition;
typedef struct {uint64_t backing,offset,size;} RcSourceRange;
typedef struct {uint64_t address,mapping; RcSourceRange range;} RcInterval;
typedef struct {uint64_t id;uint32_t index;} RcRegistryWrite;
typedef struct {uint64_t image;RcRegistryWrite hold;} RcRegistryImageBinding;
typedef struct {RcInterval interval;RcRegistryImageBinding binding;RcRegistryPosition output;uint32_t demand;}
    RcRegistryNativeImageFragment;
typedef struct {uint64_t allocation,incarnation,offset;} RcRegistryBufferLocation;
typedef struct {RcInterval interval;RcRegistryBufferLocation native;} RcRegistryBufferSpan;
typedef struct {
    RcRegistryNativeImageFragment fragment;
    RcRegistryBufferLocation native_buffer;
    uint32_t baseline;
} RcRegistryNativeImageSnapshotFragment;
typedef enum {
    RC_REGISTRY_OK, RC_REGISTRY_UNSUPPORTED, RC_REGISTRY_STALE, RC_REGISTRY_INVALID,
    RC_REGISTRY_CAPACITY, RC_REGISTRY_BLOCKED
} RcRegistryResult;
typedef struct {
    RcInterval interval;
    RcRegistryImageBinding selected;
    RcRegistryPosition selected_output;
    uint32_t demand;
} RcRegistryNativeImageFailure;
typedef struct {RcInterval receiver;RcRegistryNativeImageFailure coverage;} VkTextureAliasFailure;
typedef struct {VkImage image;uint64_t addr;} VkTexImage;
typedef struct {VkBuffer buffer;} VkMemSpan;
typedef struct {unsigned unused;} nvn_texdesc;
typedef struct {unsigned value;} TexVkFormat;
typedef struct {nvn_texdesc d;uint64_t serial; struct {size_t size;} L;} tex_t;
typedef struct {struct {VkBufferImageCopy copy;} planes[VK_TEXTURE_ALIAS_MAX_PLANES];uint32_t count;uint64_t bytes;}
    VkTextureAliasLayout;
typedef struct {int live;} VkMemoryImageHold;
typedef struct {int live; RcRegistryBufferSpan span;} VkMemImageAliasBaseline;
typedef struct {
    VkTexImage pub;
    tex_t t;
    TexVkFormat f;
} Tex;
typedef struct {
    const Tex *entry;
    VkTexImage image;
    nvn_texdesc descriptor;
    TexVkFormat format;
    uint64_t guest_bytes;
    void *allocation;
    RcInterval *mapping;
    uint32_t mapping_count;
    RcRegistryWrite *holds;
} NativeTextureOutput;
typedef struct {
    const uint8_t *guest;
    uint64_t address,bytes;
} VkTextureAliasBytes;
typedef struct {
    RcSourceRange covered;
    uint64_t writer_address;
    uint32_t source,demand;
} VkTextureAliasSlice;
'''

STUBS = r'''
typedef struct VkTextureAliasRead {
    const tex_t *receiver;
    uint64_t key, receiver_logical;
    RcRegistryPosition read;
    VkTexImage result;
    int registration_only, raw_output;
    VkMemSpan raw_source;
    uint64_t predecessor_serial;
    VkImage predecessor;
    VkMemoryImageHold *target_hold, *predecessor_hold;
    RcInterval *receiver_mapping, *demands;
    RcRegistryNativeImageSnapshotFragment *fragments;
    VkTextureAliasSlice *slices;
    VkMemImageAliasBaseline *baseline;
    ImageAliasBufferCopy *buffer_copies;
    uint32_t mapping_count,demand_count,fragment_count,source_count,buffer_count,owners;
    uint64_t stage_bytes,upload_offset,workspace_bytes,guest_bytes;
    ImageAliasSource sources[IMAGE_ALIAS_MAX_SOURCES];
    struct {VkBuffer buffer;uint8_t *map;} staging;
    uint8_t *workspace;
} VkTextureAliasRead;

static int by_key, alias_fragment_owners, bound_alias_owners;
static int locked, registry, stale_provider, diagnostics, offset_drift, mapping_drift;
static unsigned image_copies, buffer_copies, barriers, buffer_borrows, baseline_releases, markers;
static const Tex donor={.pub={17,0x2200},.t={.L={4}}};
static NativeTextureOutput projection={.entry=&donor};
static VkMemoryImageHold image_owner={.live=1};
static VkTextureAliasRead *recorded;
static void (*completion)(void *);
static uint8_t stage_bytes[64];
static const unsigned char image_bytes[4]={55,56,57,58};
static const unsigned char raw_bytes[12]={11,12,13,99,99,99,99,21,22,23,24,25};

static int rc_range_valid(RcSourceRange r){return r.backing&&r.size&&r.offset<=UINT64_MAX-r.size;}
static int rc_range_equal(RcSourceRange a,RcSourceRange b){return a.backing==b.backing&&a.offset==b.offset&&a.size==b.size;}
static int rc_registry_position_compare(RcRegistryPosition a,RcRegistryPosition b){return a.scene!=b.scene||a.ordinal!=b.ordinal;}
static int *rc_registry_runtime(void){return &registry;}
static void lock(void){assert(!locked++);}
static void unlock(void){assert(locked--==1);}
static const void *nvn_hm_get(const int *map,const void *key){
    if(map==&alias_fragment_owners&&*(const VkImage *)key==donor.pub.image)return &projection;
    assert(map==&by_key||map==&bound_alias_owners);
    return NULL;
}
static int image_alias_bound_depth_current(const Tex *e,VkImage image){(void)e;(void)image;return 0;}
static int image_alias_source_current(const Tex *e){return e==&donor;}
static int image_alias_layout_for(const VkTexImage *image,const nvn_texdesc *descriptor,const TexVkFormat *format,
                                 uint64_t guest_bytes,VkTextureAliasLayout *layout){
    assert(image->image==donor.pub.image && descriptor && format && guest_bytes==4);
    *layout=(VkTextureAliasLayout){.count=1,.bytes=4};return 1;
}
static VkMemoryImageHold *vk_mem_image_hold(VkImage image){assert(image==donor.pub.image);return &image_owner;}
static int vk_mem_image_hold_retired(const VkMemoryImageHold *hold){return !hold->live;}
static int image_alias_sample_receiver_locked(int logical,const VkTextureAliasRead *alias){
    return logical==19&&alias->receiver_logical==19;
}
static int image_alias_guest_mapping_current(uint64_t address,uint64_t bytes,const RcInterval *mapping,uint32_t count){
    return address==0x1100&&bytes==12&&mapping&&count==1&&mapping->mapping==8;
}
static uint32_t vk_mem_device_intervals(const VkMemSpan *span,uint64_t address,uint64_t bytes,RcInterval **out){
    assert(locked&&span->buffer==31&&address==0x1100&&bytes==12);
    *out=malloc(sizeof **out);assert(*out);
    **out=(RcInterval){address,8+mapping_drift,{9,80,bytes}};
    return 1;
}
static int image_alias_predecessor_matches(const VkTextureAliasRead *alias,const Tex *e){
    (void)alias;(void)e;assert(0);return 0;
}
static int vk_mem_image_alias_baseline_current(const VkMemImageAliasBaseline *owner){return owner&&owner->live;}
static const RcRegistryBufferSpan *vk_mem_image_alias_baseline_spans(const VkMemImageAliasBaseline *owner,uint32_t *count){
    assert(owner&&owner->live);*count=1;return &owner->span;
}
static int vk_mem_image_alias_baseline_source(const VkMemImageAliasBaseline *owner,uint32_t baseline,
    RcRegistryBufferLocation native,uint64_t size,VkBuffer *buffer,VkDeviceSize *offset){
    assert(owner);buffer_borrows++;
    if(!owner->live||baseline||native.allocation!=17||native.incarnation!=0||
        native.offset<0x41||size>12||native.offset-0x41>12-size)return 0;
    *buffer=31;*offset=native.offset+offset_drift;return 1;
}
static void vk_mem_image_alias_baseline_release(VkMemImageAliasBaseline **baseline){
    if(*baseline){assert((*baseline)->live);(*baseline)->live=0;baseline_releases++;}
    *baseline=NULL;
}
static const RcRegistryNativeImageSnapshotFragment snapshot[]={
    {.fragment={{0x4400,12,{9,80,3}}, {0}, {0},0}, .native_buffer={17,0,0x41}, .baseline=0},
    {.fragment={{0x2200,11,{9,83,4}}, {17,{7,2}}, {8,5},0}, .baseline=UINT32_MAX},
    {.fragment={{0x4407,12,{9,87,5}}, {0}, {8,7},0}, .native_buffer={17,0,0x48}, .baseline=0}
};
static RcRegistryResult rc_registry_native_image_snapshot_mixed(int *r,const RcInterval *demands,uint32_t count,
    const RcRegistryBufferSpan *baselines,uint32_t baseline_count,RcRegistryPosition read,
    RcRegistryNativeImageSnapshotFragment *out,uint32_t capacity,uint32_t *received,RcRegistryNativeImageFailure *failure){
    assert(locked&&r==&registry&&demands&&count==1&&capacity>=3&&read.scene==8&&read.ordinal==10&&!failure);
    if(!baselines||!baseline_count)return RC_REGISTRY_BLOCKED;
    assert(baselines[0].native.allocation==17);
    memcpy(out,snapshot,sizeof snapshot);*received=3;
    if(stale_provider)out[0].native_buffer.incarnation++;
    return RC_REGISTRY_OK;
}
static const char *cfg_get(const char *key){assert(!strcmp(key,"NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS"));return diagnostics?"24":NULL;}
static void rt_log(const char *message,...){assert(strstr(message,"alias raw fragment"));markers++;}
static void image_alias_release(void *arg){
    VkTextureAliasRead *alias=arg;assert(alias==recorded&&alias->owners);
    if(!--alias->owners)vk_mem_image_alias_baseline_release(&alias->baseline);
}
static void image_alias_cancel(void *arg,int may_have_executed){(void)may_have_executed;image_alias_release(arg);}
static void vk_completion_add_owned(uint64_t fence,void (*done)(void *),void (*cancel)(void *,int),void *context){
    assert(fence==8&&!completion&&done&&cancel);completion=done;recorded=context;
}
static void barrier(VkCommandBuffer cb,uint64_t source,uint64_t source_access,uint64_t dest,uint64_t access){
    assert(cb==77&&source&&source_access&&dest&&access);barriers++;
}
static void vkCmdCopyImageToBuffer(VkCommandBuffer cb,VkImage image,int layout,VkBuffer dst,uint32_t count,const VkBufferImageCopy *reg){
    assert(cb==77&&image==17&&layout==VK_IMAGE_LAYOUT_GENERAL&&dst==32&&count==1&&reg->bufferOffset==16);
    memcpy(stage_bytes+reg->bufferOffset,image_bytes,sizeof image_bytes);image_copies++;
}
static void vkCmdCopyBuffer(VkCommandBuffer cb,VkBuffer src,VkBuffer dst,uint32_t count,const VkBufferCopy *reg){
    assert(cb==77&&src==31&&dst==32&&count==1);
    assert((reg->srcOffset==0x41&&reg->dstOffset==0&&reg->size==3)||
           (reg->srcOffset==0x48&&reg->dstOffset==20&&reg->size==5));
    assert(recorded&&recorded->baseline&&recorded->baseline->live&&recorded->owners==2);
    memcpy(stage_bytes+reg->dstOffset,raw_bytes+(reg->srcOffset-0x41),reg->size);buffer_copies++;
}
static int texture_alias_project(const nvn_texdesc *desc,const VkTextureAliasLayout *layout,
    uint8_t *guest,uint8_t *linear,int forward){
    assert(desc&&layout->bytes==4&&!forward);memcpy(guest,linear,layout->bytes);return 1;
}
'''

MAIN = r'''
int main(void){
    const tex_t receiver={.serial=4};
    VkMemImageAliasBaseline owner={.live=1,.span={{0x4400,12,{9,80,12}},{17,0,0x41}}};
    RcInterval demand={0x1100,8,{9,80,12}};
    RcRegistryNativeImageSnapshotFragment fragments[3], scratch[3];
    memcpy(fragments,snapshot,sizeof fragments);
    VkTextureAliasSlice slices[3];
    uint8_t workspace[32]={0};
    VkTextureAliasRead alias={
        .receiver=&receiver, .receiver_logical=19,.registration_only=1,.read={8,10},.result={0,0x1100},
        .receiver_mapping=&demand,.mapping_count=1,.demands=&demand,.demand_count=1,
        .fragments=fragments,.fragment_count=3,.slices=slices,
        .guest_bytes=12,.workspace_bytes=12,.workspace=workspace,.owners=1,.staging={32,stage_bytes}
    };
    VkTextureAliasFailure failure={0};
    // Gaps cannot silently select unretained raw Vulkan memory.
    assert(image_alias_capture_sources(&alias,1,&failure)==RC_REGISTRY_INVALID&&!buffer_borrows);
    free(alias.buffer_copies);alias.buffer_copies=NULL;
    alias.baseline=&owner;
    fragments[0].native_buffer.offset=0x4c;
    assert(image_alias_capture_sources(&alias,1,&failure)==RC_REGISTRY_STALE&&buffer_borrows==1);
    free(alias.buffer_copies);alias.buffer_copies=NULL;
    fragments[0]=snapshot[0];
    fragments[0].fragment.interval.range.offset=79;
    assert(image_alias_capture_sources(&alias,1,&failure)==RC_REGISTRY_INVALID&&buffer_borrows==1);
    free(alias.buffer_copies);alias.buffer_copies=NULL;
    fragments[0]=snapshot[0];
    offset_drift=1;
    assert(image_alias_capture_sources(&alias,1,&failure)==RC_REGISTRY_STALE&&buffer_borrows==2);
    free(alias.buffer_copies);alias.buffer_copies=NULL;
    offset_drift=0;
    alias.stage_bytes=VK_TEXTURE_ALIAS_MAX_BYTES;
    assert(image_alias_capture_sources(&alias,1,&failure)==RC_REGISTRY_CAPACITY&&buffer_borrows==3);
    free(alias.buffer_copies);alias.buffer_copies=NULL;
    alias.stage_bytes=0;
    assert(image_alias_capture_sources(&alias,1,&failure)==RC_REGISTRY_OK);
    assert(alias.source_count==1&&alias.buffer_count==2&&alias.stage_bytes==25&&alias.workspace_bytes==16);
    alias.upload_offset=32;
    assert(image_alias_read_current_with(&alias,alias.read,scratch,3));
    stale_provider=1;
    assert(!image_alias_read_current_with(&alias,alias.read,scratch,3)); // Same bytes, different native incarnation.
    stale_provider=0;
    owner.live=0;
    assert(!image_alias_read_current_with(&alias,alias.read,scratch,3));
    owner.live=1;
    alias.raw_output=1;
    alias.raw_source=(VkMemSpan){31};
    alias.receiver=NULL; // A buffer gather must not rediscover a texture receiver.
    assert(image_alias_read_current_with(&alias,alias.read,scratch,3));
    mapping_drift=1;
    assert(!image_alias_read_current_with(&alias,alias.read,scratch,3));
    mapping_drift=0;
    diagnostics=1;
    vk_texture_alias_read_record(&alias,77,8);
    assert(completion&&barriers==2&&image_copies==1&&buffer_copies==2&&markers==2&&alias.owners==2);
    const uint8_t expected[12]={11,12,13,55,56,57,58,21,22,23,24,25};
    assert(image_alias_compose_guest(&alias)&&!memcmp(workspace,expected,sizeof expected));
    uint32_t part=slices[2].demand;
    slices[2].demand++;
    assert(!image_alias_compose_guest(&alias)); // An uncovered/extra slice may not be treated as zeros.
    slices[2].demand=part;
    completion(recorded);
    assert(alias.owners==1&&owner.live&&!baseline_releases);
    image_alias_release(&alias);
    assert(!alias.baseline&&!owner.live&&baseline_releases==1);
    free(alias.buffer_copies);

    // A completely covered ordinary image still needs neither a raw lease nor an extra copy.
    VkTextureAliasRead image_only={
        .result={0,0x1103},.demands=&demand,.demand_count=1,.fragments=&fragments[1],.fragment_count=1,
        .slices=slices,.guest_bytes=4,.workspace_bytes=4,.workspace=workspace,.staging={32,stage_bytes}
    };
    demand=(RcInterval){0x1103,8,{9,83,4}};
    const RcRegistryNativeImageFragment producer = fragments[1].fragment;
    RcInterval storage = producer.interval;
    RcRegistryWrite old_hold = producer.binding.hold;
    projection = (NativeTextureOutput){.image=donor.pub,.descriptor=donor.t.d,.format=donor.f,.guest_bytes=4,
        .allocation=&image_owner,.mapping=&storage,.mapping_count=1,.holds=&old_hold};
    storage.mapping++;
    assert(image_alias_capture_sources(&image_only,1,&failure)==RC_REGISTRY_STALE);
    storage.mapping--;
    assert(image_alias_capture_sources(&image_only,1,&failure)==RC_REGISTRY_OK);
    assert(image_only.source_count==1&&!image_only.baseline&&!image_only.buffer_count&&image_only.stage_bytes==4);
    memcpy(stage_bytes,image_bytes,sizeof image_bytes);
    assert(image_alias_compose_guest(&image_only)&&!memcmp(workspace,image_bytes,sizeof image_bytes));
    puts("Mixed texture read: exact raw offsets, image overlay, cover, revalidation and native completion owner passed");
    return 0;
}
'''


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--texture-source", type=Path, default=root / "runtime/vk_texture.c")
    parser.add_argument("--layout-source", type=Path, default=root / "runtime/vk_texture_alias_bytes.h")
    args = parser.parse_args()
    texture = args.texture_source.read_text(encoding="utf-8")
    layout = args.layout_source.read_text(encoding="utf-8")

    def extract(name):
        declaration = re.search(r"^[a-zA-Z_0-9 *]+[ *]" + name + r"\([^;{]*\)\s*\{", texture, re.M)
        assert declaration, name
        return function(texture[declaration.start():], name)

    types = texture[texture.index("enum { IMAGE_ALIAS_MAX_SOURCES"):texture.index("struct VkTextureAliasRead {")]
    source = PREFIX + types + STUBS + "\n".join(map(extract, (
        "image_alias_stage_buffer", "native_texture_output_contains", "image_alias_capture_sources", "image_alias_fragment_equal",
        "image_alias_read_current_with", "vk_texture_alias_read_record",
    ))) + function(layout, "texture_alias_compose") + extract("image_alias_compose_guest") + MAIN
    cc = Path(os.environ["CC"])
    env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
    with tempfile.TemporaryDirectory(prefix="mixed-image-buffer-") as directory:
        cfile = Path(directory) / "check.c"
        binary = cfile.with_suffix(".exe")
        cfile.write_text(source, encoding="utf-8")
        subprocess.run([str(cc), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fsanitize-trap=undefined", str(cfile), "-o", str(binary)],
                       env=env, check=True)
        subprocess.run([str(binary)], env=env, check=True, timeout=20)


if __name__ == "__main__":
    main()

