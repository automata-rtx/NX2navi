"""Exercise the bounded opt-in attachment observer independently of Vulkan."""
from pathlib import Path
import hashlib
import json
import os
import subprocess
import tempfile


here = Path(__file__).resolve().parent
source_file = here / 'runtime/vk_native_image_plane_memory.inc'
source = source_file.read_text()
seed = source.index('typedef struct { VkImagePlane seed;')
end = source.index('typedef struct {\n    RcSourceRange *ranges;', seed)
prefix = r'''
#include <assert.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uintptr_t VkImage;
typedef uintptr_t VkImageView;
typedef struct {uint64_t scene, ordinal;} RcRegistryPosition;
typedef struct {uint64_t backing, offset, size;} Range;
typedef struct {uint64_t address,mapping; Range range;} RcInterval;
typedef struct {uint64_t id;} Owner;
typedef struct {RcInterval interval; struct {VkImage image;uint32_t format;} recipe; uint64_t birth; Owner owner;} VkImagePlane;
typedef struct {VkImagePlane plane;RcRegistryPosition output;uint64_t batch;int preserves;} VkImagePlaneWrite;
typedef struct {unsigned gate,cause,writer_kind,writer_state,guard_reason;Owner blocker;
 RcRegistryPosition blocking_output;RcInterval blocking_interval;} RcRegistryNativeImageFailure;
typedef struct {const char *reason;RcInterval current;RcRegistryNativeImageFailure failure;} VkPlaneLoadDiagnosis;
typedef struct {struct {uint64_t generation;} fact;} VkNativeImageHold;
enum {OP_CLEAR_COLOR=9,OP_CLEAR_DS};
static VkNativeImageHold other={.fact.generation=88};
static VkNativeImageHold *selected=&other;
static int cmd_lock, on;
static int64_t world=-1;
static char rows[8][1400];
static unsigned nrows;
static int rt_knob(const char *name,const char *fallback) {
 assert(!strcmp(name,"IMAGE_PLANE_WATCH") && !strcmp(fallback,"0"));return on;
}
static void rt_log(const char *format,...) {
 assert(nrows<8);
 va_list args;va_start(args,format);vsnprintf(rows[nrows++],sizeof rows[0],format,args);va_end(args);
}
static int64_t frame_step_world_us(void) {return world;}
static void native_image_lock(void) {assert(!cmd_lock);cmd_lock=1;}
static void plat_rmutex_unlock(int *p) {assert(*p);*p=0;}
static VkNativeImageHold **native_image_link(VkImage image) {assert(image==12);return &selected;}
static RcRegistryPosition vk_exec_resource_position(void) {return (RcRegistryPosition){1,13};}
static int rc_registry_position_compare(RcRegistryPosition a,RcRegistryPosition b) {
 if(a.scene!=b.scene)return a.scene>b.scene?1:-1;
 return (a.ordinal>b.ordinal)-(a.ordinal<b.ordinal);
}
'''
test = r'''
int main(void) {
 VkImagePlaneWrite color={.plane={.recipe={11,37},.birth=31,.owner={40},.interval={0x2000,4,{2,0x1000,64}}},.output={1,5},.batch=1};
 VkImagePlaneWrite depth={.plane={.recipe={13,126},.birth=32,.owner={41},.interval={0x4000,4,{2,0x3000,64}}},.output={1,7},.batch=1};
 world=100;
 vk_native_plane_watch_seed(&color,OP_CLEAR_COLOR);
 vk_native_plane_watch_finish();
 assert(!nrows && !plane_watch_pending);
 on=1;plane_watch_enabled=-1;world=-1;
 vk_native_plane_watch_seed(&color,OP_CLEAR_COLOR);
 assert(!nrows);
 world=100;
 vk_native_plane_watch_seed(&color,OP_CLEAR_COLOR);
 vk_native_plane_watch_seed(&color,OP_CLEAR_COLOR);
 vk_native_plane_watch_seed(&depth,OP_CLEAR_DS);
 assert(nrows==2 && plane_watch_pending==3);
 assert(!vk_native_plane_watch_target(0x2000,11,(RcRegistryPosition){1,4}));
 assert(!vk_native_plane_watch_target(0xa000,99,(RcRegistryPosition){1,12}));
 const unsigned watch=vk_native_plane_watch_target(0x2000,12,(RcRegistryPosition){1,10});
 assert(watch==1);
 const VkPlaneLoadDiagnosis d={.reason="no-matching-plane",.current=color.plane.interval,.failure={.gate=10,.cause=4}};
 vk_native_plane_watch_load(watch,(RcRegistryPosition){1,10},300,12,500,&d);
 assert(nrows==3 && strstr(rows[2],"same_birth=0") && strstr(rows[2],"gate=10 cause=4"));
 native_image_lock();native_plane_watch_lost(&depth.plane,"plane-retired-before-load");plat_rmutex_unlock(&cmd_lock);
 assert(nrows==4 && !plane_watch_pending && strstr(rows[3],"plane-retired-before-load"));
 vk_native_plane_watch_finish();
 assert(nrows==4);
 memset(plane_watch,0,sizeof plane_watch);
 vk_native_plane_watch_seed(&color,OP_CLEAR_COLOR);
 vk_native_plane_watch_finish();
 assert(nrows==7 && strstr(rows[5],"no-following-load") && strstr(rows[6],"no-world-seed"));
}
'''

compiler = Path(os.environ['CC'])
env = dict(os.environ, PATH=str(compiler.parent) + os.pathsep + os.environ['PATH'])
with tempfile.TemporaryDirectory(prefix='bounded-load-watch-', dir=here) as temporary:
    fixture = Path(temporary) / 'check.c'
    fixture.write_text(prefix + source[seed:end] + test, encoding='utf-8')
    executable = fixture.with_suffix('.exe')
    subprocess.run([str(compiler), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                    '-fsanitize-trap=all', str(fixture), '-o', str(executable)], env=env, check=True)
    subprocess.run([str(executable)], env=env, check=True)

receipt = {'status': 'pass', 'max_watched_births': 2, 'source_sha256': hashlib.sha256(source_file.read_bytes()).hexdigest()}
(here / 'watch-check.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
