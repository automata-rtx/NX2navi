"""Exercise metadata-only destination declarations from the real transfer adapter."""
from pathlib import Path
import os, re, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
CC = Path(os.environ["CC"])
source = (ROOT / "runtime/vk_exec_xfer.c").read_text()
def function(name):
    m = re.search(r"^(?:static )?(?:int|void) " + name + r"\([^;]*?\)\s*\{", source, re.M)
    if not m: raise RuntimeError(name)
    start = source.index("{", m.start()); end = start + 1; depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}"); end += 1
    return source[m.start():end]
prefix = r'''
#include <assert.h>
#include <stdio.h>
#include "nvn_api.h"
#include "resource_core_registry.h"
typedef struct { int64_t copy_stride; } VkExec;
typedef void (*VkExecEffectEmit)(void *, uint64_t, uint64_t, RcRegistryWriterKind);
static unsigned called;
static uint64_t output_addr, output_size;
static RcRegistryWriterKind output_kind;
static void capture(void *context, uint64_t addr, uint64_t size, RcRegistryWriterKind kind) {
    assert(context == &called); called++; output_addr=addr; output_size=size; output_kind=kind;
}
// Block format behavior; production payload layouts and enum values come from the real NVN headers.
int nvn_fmt_bpb(int format, int *bw, int *bh) {
    *bw=*bh= format==1 ? 4:1; return format==1 ? 16:4;
}
'''
main = r'''
int main(void) {
    VkExec ex={0};
    p_copy_b2b copy={.src=4096,.dst=8192,.size=200};
    assert(vk_exec_xfer_effects(&ex,OP_COPY_B2B,&copy,capture,&called));
    assert(called==1 && output_addr==8192 && output_size==200 && output_kind==RC_REGISTRY_BUFFER);
    copy.dst=UINT64_MAX-100;
    assert(!vk_exec_xfer_effects(&ex,OP_COPY_B2B,&copy,capture,&called) && called==1);
    p_clear_buf clear={.addr=8193,.size=64};
    assert(vk_exec_xfer_effects(&ex,OP_CLEAR_BUF,&clear,capture,&called) && called==1);
    tex_t tex={0}; tex.mem=(void *)(uintptr_t)16384; tex.L.size=1024; tex.d.format=1;
    p_copy_b2t img={.src=32768,.tex=&tex,.r={.width=9,.height=5,.depth=3}};
    ex.copy_stride=64;
    assert(vk_exec_xfer_effects(&ex,OP_COPY_T2B,&img,capture,&called));
    assert(output_addr==32768 && output_size==368); // 3x2 block rows, 48 last-row bytes, stride64.
    assert(vk_exec_xfer_effects(&ex,OP_COPY_B2T,&img,capture,&called));
    assert(output_addr==16384 && output_size==1024 && output_kind==RC_REGISTRY_IMAGE);
    img.r.width=0;
    assert(!vk_exec_xfer_effects(&ex,OP_COPY_T2B,&img,capture,&called));
    img.r.width=9; ex.copy_stride=INT64_MAX-15;
    assert(!vk_exec_xfer_effects(&ex,OP_COPY_T2B,&img,capture,&called));
    p_report_counter report={.addr=65536};
    assert(vk_exec_xfer_effects(&ex,OP_REPORT_COUNTER,&report,capture,&called));
    assert(output_size==sizeof(NVNcounterData));
    p_signal_event event={.val=(void *)(uintptr_t)65536};
    assert(vk_exec_xfer_effects(&ex,OP_SIGNAL_EVENT,&event,capture,&called));
    assert(output_size==4);
    assert(!vk_exec_xfer_effects(&ex,OP_DRAW,NULL,capture,&called));
    puts("transfer effect declarations: exact pitches, images, callback writes, rejected dimensions and overflow passed");
}
'''
work=ROOT/"build/test";work.mkdir(parents=True,exist_ok=True)
work.resolve().relative_to(ROOT.resolve())
env=dict(os.environ,PATH=str(CC.parent)+os.pathsep+os.environ.get("PATH",""))
with tempfile.TemporaryDirectory(prefix="resource-xfer-",dir=work) as tmp:
    c=Path(tmp)/"check.c";exe=c.with_suffix(".exe")
    c.write_text(prefix+"\n".join(function(n) for n in ("effect_emit_range","effect_emit_texture","vk_exec_xfer_effects"))+main)
    subprocess.run([str(CC),"-std=gnu11","-O1","-Wall","-Wextra","-Werror","-fsanitize=undefined","-fsanitize-trap=all",
       "-I"+str(ROOT/"runtime"),"-IF:/Games/2X2Navi/build-cache/gen","-IF:/Games/2X2Navi/build-cache/lift",str(c),"-o",str(exe)],env=env,check=True)
    subprocess.run([str(exe)],env=env,check=True)
