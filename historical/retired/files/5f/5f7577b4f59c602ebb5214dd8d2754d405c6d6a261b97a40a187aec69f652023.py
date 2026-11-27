"""Check exact-plane fast rejection and compatibility memo revalidation."""
from pathlib import Path
import hashlib
import json
import os
import subprocess
import tempfile


here = Path(__file__).resolve().parent
lane = here.parent / 'lane/runtime'
memory = (lane / 'vk_native_image_plane_memory.inc').read_text()
draw = (lane / 'vk_image_plane_draw.inc').read_text()
lookup = memory[memory.index('static int native_plane_lookup('):memory.index('int vk_native_plane_write(')]
gate = draw[draw.index('typedef struct {\n    uint64_t publication, topology;'):
            draw.index('// The render pass already chose')]

prefix = r'''
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
typedef struct {uint64_t scene, ordinal;} RcRegistryPosition;
typedef struct {uint64_t backing, offset, size;} Range;
typedef struct {uint64_t address, mapping; Range range;} RcInterval;
typedef struct {RcInterval interval; uint64_t window;} VkNativeMapping;
typedef struct {uint64_t id;} Owner;
typedef struct {uint64_t birth, topology; int authored_format; RcRegistryPosition output; Owner owner;} VkImagePlane;
typedef struct VkNativeImageHold VkNativeImageHold;
struct VkNativeImageHold {VkImagePlane plane; uint64_t image, plane_spans; const RcInterval *plane_demands;
 struct {struct {VkNativeMapping original;} placement;} fact; VkNativeImageHold *plane_next;};
typedef struct {VkNativeMapping mapping; int format; RcRegistryPosition at;} VkExec;
typedef struct {int unused;} VkPipeInfo;
static uint64_t publication=1, topology=2;
static uint32_t candidate_calls, proof_calls;
static int content_proved;
static int cmd_lock;
static VkNativeImageHold *head;
static uint64_t vk_native_plane_dependency_epoch(void) {return publication;}
static uint64_t vk_native_effect_topology(void) {return topology;}
static void native_image_lock(void) {assert(!cmd_lock);cmd_lock=1;}
static void plat_rmutex_unlock(int *lock) {assert(*lock);*lock=0;}
static VkNativeImageHold **plane_bucket(RcInterval interval) {(void)interval;return &head;}
static int vk_native_plane_read_possible(void) {return head!=NULL;}
static int rc_registry_position_valid(RcRegistryPosition p) {return p.scene!=0;}
static int rc_registry_position_compare(RcRegistryPosition a, RcRegistryPosition b) {
 if(a.scene!=b.scene)return a.scene>b.scene?1:-1;
 return (a.ordinal>b.ordinal)-(a.ordinal<b.ordinal);
}
static int vk_native_mapping_equal(const VkNativeMapping *a,const VkNativeMapping *b) {
 return a->window==b->window && a->interval.address==b->interval.address && a->interval.mapping==b->interval.mapping &&
  a->interval.range.backing==b->interval.range.backing && a->interval.range.offset==b->interval.range.offset &&
  a->interval.range.size==b->interval.range.size;
}
static int rc_registry_runtime(void) {return 1;}
static int rc_registry_native_image_resident_covers(int reg,uint64_t img,const Owner *owner,unsigned count,
 const RcInterval *demands,uint64_t spans,RcRegistryPosition read) {
 (void)reg;(void)img;(void)owner;(void)count;(void)demands;(void)spans;(void)read;
 ++proof_calls;return content_proved;
}
'''

candidate = r'''
static int plane_sample_candidate(const VkExec *ex,const VkPipeInfo *info) {
 (void)info;
 ++candidate_calls;
 VkImagePlane selected;
 return vk_native_plane_dependency(&ex->mapping,ex->format,ex->at,&selected);
}
'''

test = r'''
int main(void) {
 const VkNativeMapping requested={{0x8000100000,4,{2,0x100000,64}},3};
 const VkExec ex={requested,37,{4,20}};
 const VkPipeInfo info={0};
 VkNativeImageHold different={.plane={.birth=1,.topology=2,.authored_format=37,.output={3,11},.owner={1}},.image=91,
      .fact.placement.original={{0x8000200000,4,{2,0x200000,64}},3}};
 VkNativeImageHold original={.plane={.birth=2,.topology=2,.authored_format=37,.owner={2}},.image=92,
      .fact.placement.original=requested,.plane_next=&different};
 head=&original;
 VkImagePlane selected;
 PlaneSampleGate memo=plane_sample_gate(&ex,&info);
 assert(!memo.possible && candidate_calls==1 && !proof_calls);
 assert(!plane_sample_gate_changed(&ex,&info,&memo) && candidate_calls==1);
 ++publication;
 assert(!plane_sample_gate_changed(&ex,&info,&memo) && candidate_calls==2);
 original.plane.output=(RcRegistryPosition){4,21};
 ++publication;
 assert(!plane_sample_gate_changed(&ex,&info,&memo) && candidate_calls==3);
 original.plane.output=(RcRegistryPosition){4,13};
 ++publication;
 assert(plane_sample_gate_changed(&ex,&info,&memo) && candidate_calls==4 && memo.possible && !proof_calls);
 assert(!plane_sample_gate_changed(&ex,&info,&memo));
 assert(vk_native_plane_dependency(&requested,37,ex.at,&selected) && selected.birth==2);
 assert(!vk_native_plane_find(&requested,37,ex.at,&selected) && proof_calls==1);
 content_proved=1;
 assert(vk_native_plane_find(&requested,37,ex.at,&selected) && selected.birth==2 && proof_calls==2);
 ++topology;
 memo=plane_sample_gate(&ex,&info);
 assert(!memo.possible);
 original.plane.topology=topology;
 original.fact.placement.original.interval.mapping++;
 ++publication;
 assert(!plane_sample_gate_changed(&ex,&info,&memo));
 original.fact.placement.original=requested;
 original.plane.birth++;
 ++publication;
 assert(plane_sample_gate_changed(&ex,&info,&memo));
 assert(vk_native_plane_dependency(&requested,37,ex.at,&selected) && selected.birth==3);
}
'''

compiler = Path(os.environ['CC'])
env = dict(os.environ, PATH=str(compiler.parent) + os.pathsep + os.environ['PATH'])
with tempfile.TemporaryDirectory(prefix='memo-dependency-', dir=here) as temporary:
    fixture = Path(temporary) / 'check.c'
    fixture.write_text(prefix + lookup + candidate + gate + test, encoding='utf-8')
    executable = fixture.with_suffix('.exe')
    subprocess.run([str(compiler), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                    '-fsanitize-trap=all', str(fixture), '-o', str(executable)], env=env, check=True)
    subprocess.run([str(executable)], env=env, check=True)

receipt = {'status': 'pass', 'independent_rejections': ['ordinary memo stable', 'unrelated publication', 'later writer',
           'wrong mapping', 'stale topology', 'current content unproved'],
           'actual_source_sha256': {name: hashlib.sha256((lane / name).read_bytes()).hexdigest() for name in
                                    ('vk_native_image_plane_memory.inc', 'vk_image_plane_draw.inc', 'vk_exec_draw.c')}}
(here / 'memo-dependency.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
