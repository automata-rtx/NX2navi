"""Check settled graphics frontier against the actual command effect disposal and placed registry."""
from hashlib import sha256
from pathlib import Path
import json
import os
import subprocess
import sys

HERE=Path(__file__).resolve().parent
BASE=HERE.parent/"resource-core-hybrid-12d/baseline-60e58dbb"
ACTIVE=HERE.parent/"resource-core-hybrid-12g/inputs/runtime"
LANE=HERE/"lane/runtime"
sys.path.insert(0,str(BASE/"tests"))
sys.path.insert(1,str(HERE.parents[1]/"tests"))

control=r'''
enum {
    BOTH_SETTLED, SETTLED_LATE, MAY_EXECUTE, NO_STAMP, UNHANDED, WRONG_SEED, PARTIAL_ONLY,
    NEW_QUEUE_MEMBER, REUSED_QUEUE_READER, NEWER_PENDING, ABOVE_CAPTURED_POINT, WRONG_PART,
    EARLY_LOWER_LATE_CALLBACK
};
typedef struct { int fate; RcRegistryGraphicsStamp stamp; } TestPart;
static int test_unhanded(const void *opaque) {return ((const TestPart *)opaque)->fate==0;}
static int test_handed(const void *opaque) {
    return ((const TestPart *)opaque)->fate;
}
static RcRegistryGraphicsStamp test_graphics_stamp(const void *opaque) {return ((const TestPart *)opaque)->stamp;}
static void test_part_drop(void *opaque,void *owner,int unknown) {
    (void)unknown;assert(opaque==owner);
}
static void declare_opaque(RcRegistryPosition at,int stamped,TestPart *part) {
    ResourceCommandEffects *effect=command(at.scene,at.ordinal);
    RcRegistryWrite guard;
    assert(resource_effects_opaque_intervals(effect,&guard)==RC_REGISTRY_OK);
    seal(at.scene,at.ordinal);
    ResourceCommandEffects *previous=resource_effects_enter(effect);
    resource_effects_emitted();
    resource_effects_retain_part_disposition(part,test_unhanded,test_handed,test_graphics_stamp,part,test_part_drop);
    if (stamped)resource_effects_record_opaque_part((RcRegistryNativeRecording){10+at.scene,0x99000+at.scene});
    resource_effects_leave(previous);
    handoff(at.scene,at.ordinal);
    resource_effects_release(effect);
}
static void completed_guard_placed(void) {
    const RcInterval whole={0x8000010000ull,9,{8,0x10000,65536}};
    const RcRegistryPosition full={3,5}, read={4,2};
    for (int mode=BOTH_SETTLED;mode<=EARLY_LOWER_LATE_CALLBACK;mode++) {
        registry=rc_registry_create((RcRegistryConfig){16,32,4}); assert(registry);
        TestPart first={RC_EFFECT_PART_COMPLETED,{6,20,11}};
        TestPart second={mode==UNHANDED?0:mode==MAY_EXECUTE?RC_EFFECT_PART_HANDED:RC_EFFECT_PART_COMPLETED,
                         {mode==NEW_QUEUE_MEMBER?7:6,25,mode==WRONG_PART?149:12}};
        declare_opaque((RcRegistryPosition){1,3},1,&first);
        assert(nq==1);
        if (mode!=EARLY_LOWER_LATE_CALLBACK) {q[0].done(q[0].arg);nq=0;}
        const RcRegistryOpaqueFrontier initial=rc_registry_opaque_frontier_before(registry,6,full);
        assert(mode==EARLY_LOWER_LATE_CALLBACK ? !initial.revision :
            initial.revision && initial.point==20 && !rc_registry_unresolved_guard(registry).id);
        declare_opaque((RcRegistryPosition){2,3},mode!=NO_STAMP,&second);
        assert(nq==(mode==EARLY_LOWER_LATE_CALLBACK?2:1));
        if (mode==EARLY_LOWER_LATE_CALLBACK) {q[1].done(q[1].arg);nq=1;}
        else if (mode!=SETTLED_LATE) {
            if (mode==UNHANDED || mode==MAY_EXECUTE)
                q[0].cancel(q[0].arg,mode==MAY_EXECUTE);
            else q[0].done(q[0].arg);
            nq=0;
        }
        const RcRegistryPosition at=mode==WRONG_SEED?(RcRegistryPosition){3,3}:full;
        RcRegistryOpaqueFrontier captured=rc_registry_opaque_frontier_before(registry,6,at);
        assert(captured.revision && captured.epoch==6);
        if (mode==SETTLED_LATE) {
            assert(captured.revision==initial.revision);
            q[0].done(q[0].arg);nq=0;
            assert(rc_registry_opaque_frontier_before(registry,6,at).revision>captured.revision);
        }
        if (mode==EARLY_LOWER_LATE_CALLBACK) {
            assert(captured.point==25);
            q[0].done(q[0].arg);nq=0;
            RcRegistryOpaqueFrontier late=rc_registry_opaque_frontier_before(registry,6,at);
            assert(late.point==captured.point && late.revision>captured.revision);
        }
        if (mode==ABOVE_CAPTURED_POINT) {assert(captured.point==25); captured.point--;}
        if (mode==MAY_EXECUTE || mode==NO_STAMP || mode==NEW_QUEUE_MEMBER || mode==WRONG_PART)
            assert(rc_registry_unresolved_guard(registry).id);
        RcRegistryImageBinding bound={100,{0}};
        assert(rc_registry_image_hold_begin_extents(registry,bound.image,&whole,1,&bound.hold)==RC_REGISTRY_OK);
        assert(rc_registry_image_memory(registry,bound,(RcRegistryImageMemory){642,0,65536}));
        seal(full.scene,full.ordinal);
        const RcRegistryNativeRecording recording={300,0x8425};
        assert(rc_registry_placed_image_written(registry,bound,whole,full,mode!=PARTIAL_ONLY));
        if (mode==PARTIAL_ONLY)
            assert(rc_registry_placed_attachment_advance(registry,bound,51,full,recording,(RcRegistryPosition){0}));
        else assert(rc_registry_native_attachment_write(registry,bound,51,full,recording,1));
        RcRegistryWrite new_pending={0};
        if (mode==NEWER_PENDING)
            assert(rc_registry_write_guard_begin_reason_at(registry,RC_REGISTRY_UNKNOWN,(RcRegistryPosition){3,7},
                RC_REGISTRY_GUARD_COMMAND_OPAQUE,&new_pending)==RC_REGISTRY_OK);
        seal(read.scene,read.ordinal);
        const int selected=rc_registry_placed_image_read_frontier(registry,bound,whole,full,full,read,1,
            mode==REUSED_QUEUE_READER?7:6,captured);
        assert(selected==(mode==BOTH_SETTLED||mode==UNHANDED));
        assert(!rc_registry_placed_image_read_current(registry,bound,whole,full,full,read,1));
        assert(rc_registry_read_range_at(registry,(RcSourceRange){22,12,16},read)==RC_REGISTRY_BLOCKED);
        if (new_pending.id) assert(rc_registry_write_cancel(registry,new_pending)==RC_REGISTRY_OK);
        rc_registry_destroy(registry);
    }
    puts("13 exact graphics completion frontier controls passed (including queue reuse, wrong part, mixed uncertain and true cancellation)");
}
'''
path=BASE/"tests/resource_command_effects_check.py"
src=path.read_text(encoding="utf8").split("draw=(ROOT/",1)[0]
src=src.replace("ROOT=Path(__file__).resolve().parents[1]", f"ROOT=Path({str(BASE)!r})")
src=src.replace("(ROOT/'runtime/resource_command_effects.c')",f"Path({str(LANE/'resource_command_effects.c')!r})")
fixture={}
os.environ['CC']='C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe'
exec(src,fixture)
prefix=fixture["prefix"].replace('#include "resource_command_effects.h"','#include <string.h>\n#include "resource_core_registry.h"\n#include "resource_command_effects.h"')
prefix=prefix.replace('#define rc_registry_runtime() registry',
    'static RcRegistry *test_registry(void) {return registry;}\n#define rc_registry_runtime() test_registry()')
helpers=r'''
int vk_regular_buffer_trace(void) {return 0;}
static ResourceCommandEffects *command(uint64_t scene,uint64_t ordinal){
 assert(rc_registry_declare_through(registry,(RcRegistryPosition){scene,ordinal-1})==RC_REGISTRY_OK);
 return resource_effects_create((RcRegistryPosition){scene,ordinal});
}
static void seal(uint64_t scene,uint64_t ordinal){
 assert(rc_registry_declare_through(registry,(RcRegistryPosition){scene,ordinal})==RC_REGISTRY_OK);
}
static void handoff(uint64_t scene,uint64_t ordinal){
 assert(rc_registry_handoff_through(registry,(RcRegistryPosition){scene,ordinal})==RC_REGISTRY_OK);
}
'''
test=HERE/"host-command-effects.c"
test.write_text(prefix+fixture["source"]+"\n"+fixture["image"]+"\n"+helpers+control+
    "\nint main(void){completed_guard_placed(); return 0;}\n",encoding="utf8")
compiler=Path("C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe")
executable=test.with_suffix(".exe")
env=dict(os.environ,PATH=str(compiler.parent)+os.pathsep+os.environ["PATH"])
subprocess.run([str(compiler),"-std=gnu11","-O1","-Wall","-Wextra","-Werror","-fsanitize=undefined","-fsanitize-trap=all",
                "-DRC_REGISTRY_SINGLE_THREADED","-I",str(LANE),"-I",str(ACTIVE),"-I",str(BASE/"runtime"),
                str(test),str(LANE/"resource_core_registry.c"),"-o",str(executable)],env=env,check=True)
subprocess.run([str(executable)],env=env,check=True)
(HERE/"host-check.json").write_text(json.dumps({"cases":13,"status":"passed","registry":sha256((LANE/'resource_core_registry.c').read_bytes()).hexdigest(),
     "effects":sha256((LANE/'resource_command_effects.c').read_bytes()).hexdigest()},indent=2)+"\n",encoding="utf8")

