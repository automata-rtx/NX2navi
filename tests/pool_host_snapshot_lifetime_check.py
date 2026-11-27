"""Check real host-snapshot bind ownership and one-shot ordered allocation recovery."""

import os
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
MODEL = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_POOL_FALLBACK_EVENT(...) ((void)0)
typedef uint64_t VkCommandBuffer, VkBuffer, VmaAllocation;
typedef int VkResult;
enum {VK_NOT_READY=1, VK_ERROR_OUT_OF_HOST_MEMORY=-1, RC_ADMISSION_NO_RECORDS=4};
enum {VK_SYNC_PART_UNAVAILABLE, VK_SYNC_PART_OWNED, VK_SYNC_PART_ALREADY_OWNED};
typedef enum {VK_SYNC_PROGRESS_UNAVAILABLE, VK_SYNC_PROGRESS_COMPLETE,
    VK_SYNC_PROGRESS_STOPPED, VK_SYNC_PROGRESS_STOPPED_AFTER_CUT} VkSyncProgressResult;
typedef enum {VK_EXEC_GRAPHICS_READY, VK_EXEC_GRAPHICS_INVALIDATED, VK_EXEC_GRAPHICS_STOPPED} VkExecGraphicsResult;
typedef struct {uint64_t scene, ordinal;} RcRegistryPosition;
typedef struct {unsigned set, binding;} GfxShaderRes;
typedef int GfxShader;
typedef struct {uint64_t fence; VkCommandBuffer cb;} VkExec;
enum {RC_BUDGET_RAM=0,RC_BUDGET_COMMIT=1,RC_BUDGET_GPU_FIRST=3,RC_BUDGET_GPU_HEAPS=3};
typedef struct {int records_available;struct {uint64_t amount[6];} available;} RcBudgetReadiness;
typedef struct {
    int selected, owner_full, can_reuse;
    unsigned memory_type;
    RcBudgetReadiness before;
} RcVmaDependency;
static void resource_core_budget_readiness(int required,RcBudgetReadiness *out) {
    assert(required);*out=(RcBudgetReadiness){.records_available=1,.available={{256,256,0,256}}};
}
typedef struct {
    int stage, admission;
    unsigned memory_type, memory_heap;
    struct {int status; unsigned capacity_mask, unknown_mask, stale_mask;} budget;
} RcVmaRefusal;
static int vk_vma;
static struct {void *vma;} context={&vk_vma};
static __typeof__(&context) vk_ctx(void) {return &context;}
static unsigned destroyed[32], destroyed_count;
static void resource_core_vma_destroy_buffer(void *vma,VkBuffer buffer,VmaAllocation allocation) {
    assert(vma==context.vma && buffer==allocation && buffer<32 && !destroyed[buffer]);
    destroyed[buffer]=1;
    destroyed_count++;
}

static struct Owner {
    uint64_t scene, bytes;
    VkCommandBuffer cb;
    void (*done)(void *);
    void (*cancel)(void *,int);
    void *arg;
} owners[16];
static unsigned owner_count;
static int final_fallback;
static int vk_completion_add_part_owned(uint64_t scene,VkCommandBuffer cb,void (*done)(void *),
        void (*cancel)(void *,int),void *arg,uint64_t bytes) {
    assert(scene==5 && cb && done && cancel && arg && bytes);
    if (final_fallback) return VK_SYNC_PART_UNAVAILABLE;
    for (unsigned i=0;i<owner_count;i++)
        if (owners[i].scene==scene && owners[i].cb==cb && owners[i].arg==arg && owners[i].done==done)
            return VK_SYNC_PART_ALREADY_OWNED;
    assert(owner_count<16);
    owners[owner_count++]=(struct Owner){scene,bytes,cb,done,cancel,arg};
    return VK_SYNC_PART_OWNED;
}
static void vk_completion_add_owned(uint64_t scene,void (*done)(void *),void (*cancel)(void *,int),void *arg) {
    assert(scene==5 && owner_count<16);
    owners[owner_count++]=(struct Owner){scene,0,0,done,cancel,arg};
}
static void signal_owner(VkCommandBuffer cb,int cancel) {
    for (unsigned i=0;i<owner_count;) {
        if (owners[i].cb!=cb) {i++;continue;}
        struct Owner owner=owners[i];
        owners[i]=owners[--owner_count];
        if (cancel) owner.cancel(owner.arg,0);
        else owner.done(owner.arg);
    }
}
'''
PRESSURE = r'''
typedef struct {
    RcRegistryPosition read_position;
    uint32_t opcode;
    const void *payload, *pass;
    const GfxShaderRes *pool_index_import_required;
    int pool_index_import_required_stage;
    PoolHostSnapshotPlacement pool_index_import_failure;
} VkExecGraphicsDraw;
static RcRegistryPosition position={5,100};
static VkCommandBuffer included_cb;
static unsigned captures, splits, queries;
static int pass_current=1, source_current=1, match=1, change_pass, change_source;
static int outcome=VK_SYNC_PROGRESS_COMPLETE, second_refusal;
static PoolHostSnapshotPlacement placement;
static RcRegistryPosition vk_exec_resource_position(void) {return position;}
static int rc_registry_position_compare(RcRegistryPosition a,RcRegistryPosition b) {
    return a.scene!=b.scene || a.ordinal!=b.ordinal;
}
static void *rc_registry_runtime(void) {return &context;}
static int rc_registry_provisional_read_current(void *registry,RcRegistryPosition read) {
    return registry==&context && source_current && !rc_registry_position_compare(read,position);
}
static int vk_exec_graphics_pass_current(const VkExec *ex,const void *pass) {return ex && pass && pass_current;}
static int graphics_inputs_match(const VkExec *ex,unsigned opcode,const void *payload,const VkExecGraphicsDraw *draw) {
    assert(ex && opcode==draw->opcode && payload==draw->payload);
    return match;
}
static int resource_effects_image_trace_enabled(void) {return 1;}
#define rt_log(...) do { printf(__VA_ARGS__); puts(""); } while (0)
static int graphics_pool_capture_indices(VkExec *ex,VkExecGraphicsDraw *draw,const GfxShader *const shaders[3],int domain) {
    assert(ex && draw && shaders[0] && domain && !draw->pool_index_import_failure.result);
    captures++;
    if (captures==1 || second_refusal) {
        draw->pool_index_import_failure=placement;
        return 0;
    }
    return 1;
}
static uint64_t vk_exec_graphics_pool_reclaimable(VkExec *ex,void (*completed)(void *),
        int (*eligible)(void *,void *),void *data,uint32_t *count) {
    assert(ex && completed && eligible && data && !*count);
    ++queries;
    uint64_t bytes=0;
    for (unsigned i=0;i<owner_count;i++)
        if (owners[i].scene==ex->fence && owners[i].cb==included_cb && owners[i].done==completed &&
            eligible(owners[i].arg,data)) {
            bytes+=owners[i].bytes;
            ++*count;
        }
    return bytes;
}
static VkSyncProgressResult vk_exec_graphics_pool_progress(VkExec *ex,uint64_t prior) {
    assert(ex && !prior);
    splits++;
    if (outcome==VK_SYNC_PROGRESS_COMPLETE) {
        signal_owner(included_cb,0);
        ex->cb++;
        if (change_pass) pass_current=0;
        if (change_source) source_current=0;
    }
    return outcome;
}
'''
TEST = r'''
static PoolIndexSnapshot *snapshot(VkBuffer buffer,unsigned type) {
    PoolIndexSnapshot *p=calloc(1,sizeof *p);
    assert(p);
    *p=(PoolIndexSnapshot){.refs=1,.buffer=buffer,.allocation=buffer,.memory_type=type,.host_bytes=256};
    return p;
}
static void bind(VkExec *ex,PoolIndexSnapshot *p) {
    PoolHostSnapshotBindings bindings={0};
    pool_host_snapshot_bindings=&bindings;
    pool_host_snapshot_binding_selected(p);
    pool_host_snapshot_binding_selected(p); // a second original binding resolves to the owning input
    assert(bindings.count==1);
    pool_host_snapshot_bindings_record(ex,&bindings);
    pool_host_snapshot_bindings_restore(&(PoolHostSnapshotBindings *){NULL});
}
static const int shader=1;
static const GfxShader *const shaders[3]={&shader};
static const GfxShaderRes resource={0,13};
static void reset_pressure(VkExec *ex,VkExecGraphicsDraw *draw) {
    assert(!owner_count);
    captures=splits=queries=second_refusal=change_pass=change_source=0;
    pass_current=source_current=match=1;
    outcome=VK_SYNC_PROGRESS_COMPLETE;
    placement=(PoolHostSnapshotPlacement){.result=VK_NOT_READY,.bytes=256,
        .dependency={.selected=1,.can_reuse=1,.memory_type=1,.before={.records_available=1}}};
    ex->cb=included_cb=10;
    *draw=(VkExecGraphicsDraw){.read_position=position,.opcode=26,.pass=&shader,
        .pool_index_import_required=&resource,.pool_index_import_required_stage=1};
}
int main(void) {
    VkExec ex={5,10};
    PoolIndexSnapshot *p=snapshot(1,1);
    bind(&ex,p);
    bind(&ex,p);
    assert(p->refs==2 && owner_count==1); // same part and alias are idempotent
    ex.cb=11;
    bind(&ex,p);
    assert(p->refs==3 && owner_count==2);
    signal_owner(10,0);
    assert(p->refs==2 && !destroyed[1]); // independent use outside the completed native prefix
    pool_index_snapshot_release(p);
    signal_owner(11,0);
    assert(destroyed[1] && !owner_count);

    p=snapshot(2,1);
    ex.cb=10;
    bind(&ex,p);
    signal_owner(10,0);
    assert(p->refs==1 && !destroyed[2]); // the prepared packet remains valid across the split
    ex.cb=11;
    bind(&ex,p);
    assert(p->refs==2);
    pool_index_snapshot_release(p);
    signal_owner(11,1);
    assert(destroyed[2] && !owner_count); // a known-unhanded tail needs no fence wait

    p=snapshot(3,1);
    final_fallback=1;
    bind(&ex,p);
    final_fallback=0;
    pool_index_snapshot_release(p);
    signal_owner(11,0);
    assert(!destroyed[3]);
    signal_owner(0,0);
    assert(destroyed[3]);

    VkExecGraphicsDraw draw;
    int captured;
    reset_pressure(&ex,&draw);
    p=snapshot(4,1);
    bind(&ex,p);
    pool_index_snapshot_release(p);
    ex.cb=12;
    p=snapshot(5,1);
    bind(&ex,p);
    assert(graphics_pool_capture_required_import(&ex,&draw,shaders,1,&captured)==VK_EXEC_GRAPHICS_READY);
    assert(captured && captures==2 && splits==1 && queries==1 && destroyed[4] && !destroyed[5]);
    pool_index_snapshot_release(p);
    signal_owner(12,1);
    assert(destroyed[5]);

    reset_pressure(&ex,&draw);
    p=snapshot(6,2);
    bind(&ex,p);
    pool_index_snapshot_release(p);
    assert(graphics_pool_capture_required_import(&ex,&draw,shaders,1,&captured)==VK_EXEC_GRAPHICS_READY);
    assert(!captured && captures==1 && !splits && !destroyed[6]);
    signal_owner(10,1);

    reset_pressure(&ex,&draw);
    p=snapshot(7,2);
    bind(&ex,p);
    pool_index_snapshot_release(p);
    placement.refusal.budget.status=RC_ADMISSION_NO_RECORDS;
    placement.dependency.before.records_available=0;
    second_refusal=1;
    assert(graphics_pool_capture_required_import(&ex,&draw,shaders,1,&captured)==VK_EXEC_GRAPHICS_READY);
    assert(!captured && captures==2 && splits==1 && destroyed[7]);

    reset_pressure(&ex,&draw);
    p=snapshot(8,1);
    bind(&ex,p);
    pool_index_snapshot_release(p);
    change_pass=1;
    assert(graphics_pool_capture_required_import(&ex,&draw,shaders,1,&captured)==VK_EXEC_GRAPHICS_INVALIDATED);
    assert(!captured && captures==1 && splits==1 && destroyed[8]);

    reset_pressure(&ex,&draw);
    p=snapshot(9,1);
    bind(&ex,p);
    pool_index_snapshot_release(p);
    outcome=VK_SYNC_PROGRESS_STOPPED_AFTER_CUT;
    assert(graphics_pool_capture_required_import(&ex,&draw,shaders,1,&captured)==VK_EXEC_GRAPHICS_STOPPED);
    assert(!captured && captures==1 && splits==1 && !destroyed[9]);
    signal_owner(10,0);

    reset_pressure(&ex,&draw);
    p=snapshot(10,1);
    bind(&ex,p);
    assert(graphics_pool_capture_required_import(&ex,&draw,shaders,1,&captured)==VK_EXEC_GRAPHICS_READY);
    assert(!captured && captures==1 && !splits && !destroyed[10]); // still needed by a prepared input
    signal_owner(10,0);
    pool_index_snapshot_release(p);
    assert(destroyed_count==10 && !owner_count);
    puts("immutable host snapshots: actual part references, prefix before retry, safe rebind, cancellation and absent progress passed");
}
'''


def function(source, name):
    start = re.search(r"^static [^\n]*\b" + name + r"\([^;{]+\) \{", source, re.MULTILINE)
    if not start:
        raise AssertionError(f"production function missing: {name}")
    end = source.index("\n}", start.end()) + 2
    return source[start.start():end] + "\n"


def main():
    draw_path = Path(os.environ.get("POOL_HOST_SNAPSHOT_SOURCE", ROOT / "runtime/vk_exec_draw.c"))
    source = draw_path.read_text(encoding="utf-8")
    bindings = source[source.index("#define POOL_INDEX_INPUT_LIMIT "):source.index("static void pool_host_snapshot_bindings_record(VkExec *,")]
    snapshots = source[source.index("struct PoolIndexSnapshot {"):source.index("typedef struct PoolIndexReadback")]
    unit = MODEL + bindings + snapshots + PRESSURE
    for name in ("pool_index_snapshot_release_ref", "pool_index_snapshot_release", "pool_index_snapshot_cancel",
                 "pool_host_snapshot_part_complete", "pool_host_snapshot_bindings_record", "pool_host_snapshot_binding_selected",
                 "pool_host_snapshot_reclaimable", "pool_host_snapshot_pressure_report", "graphics_pool_capture_required_import"):
        unit += function(source, name)
    compiler = Path(os.environ["CC"])
    env = dict(os.environ, PATH=str(compiler.parent) + os.pathsep + os.environ.get("PATH", ""))
    with tempfile.TemporaryDirectory(prefix="pool-host-snapshot-") as temp:
        check = Path(temp) / "check.c"
        check.write_text(unit + TEST, encoding="utf-8")
        exe = check.with_suffix(".exe" if os.name == "nt" else "")
        subprocess.run([str(compiler), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                        "-fsanitize-trap=all", str(check), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
