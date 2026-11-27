"""Exercise the recorder without a renderer and score its rows against an archived clock."""
import gzip
import json
import os
from pathlib import Path
import subprocess
import tempfile
from unittest.mock import patch

from score_probe import BUNDLE, HERE, ROW, decode, summarize

C_FIXTURE = r"""
#include <stdint.h>
#include <stdio.h>
typedef struct { uint64_t serial; } Program;
typedef struct { void *dc; Program *prog; } VkExec;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
static int dc_main;
static struct { uint64_t frames; } gfx_counters;
static uint64_t test_clock;
static RcRegistryPosition vk_exec_resource_position(void) { return (RcRegistryPosition){80,23}; }
static uint64_t kern_now_ns(void) { return ++test_clock; }
static uint32_t plat_thread_id(void) { return 102; }
#define rt_log(...) ((void)0)
#include "binding_audit.inc"
int main(int argc,char **argv) {
    if (argc != 2) return 1;
    Program prog={42};
    VkExec ex={&dc_main,&prog}, worker={NULL,&prog};
    if (bind_audit_pick(&ex,AUDIT_BIND)) return 2;
    bind_audit_window(argv[1],1);
    if (bind_audit_pick(&worker,AUDIT_BIND)) return 3;
    for (unsigned site=0;site<AUDIT_SITES;site++) {
        if (!bind_audit_pick(&ex,site)) return 4;
        BindAuditRow row=bind_audit_start(&ex,site,51);
        row.flags=site==AUDIT_ROW ? 0xfc1 : site==AUDIT_BIND ? 545 : 0;
        bind_audit_end(&row);
    }
    bind_audit_write();
    return bind_audit_pick(&ex,AUDIT_ROW);
}
"""

if __name__ == "__main__":
    ref = HERE.parent / "runs/diagnostic-replay-prebuild-2430819e2e-01/nx-field"
    with tempfile.TemporaryDirectory(dir=HERE) as scratch:
        work = Path(scratch)
        source = work/"fixture.c"
        source.write_text(C_FIXTURE)
        exe = work/"recorder-check.exe"
        clang = Path.home()/"AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"
        env = dict(os.environ, PATH=str(clang.parent)+os.pathsep+os.environ["PATH"])
        subprocess.run([str(clang),"-O2","-std=gnu11","-I",str(HERE/"source/runtime"),str(source),"-o",str(exe)],check=True,env=env)
        blob = work/"rows.bin"
        subprocess.run([str(exe),str(blob)],check=True,env=env)
        data=blob.read_bytes()
        rows=list(decode(data))
        assert len(rows)==3 and all(r[1]>r[0] and r[2:5]==(80,23,42) for r in rows)
        try:
            list(decode(data[:-1]))
        except ValueError:
            pass
        else:
            raise AssertionError("Accepted truncated recorder file")
        for name in ("cadence.bin.gz","run.json","waits.bin.gz"):
            os.link(ref/name, work/name)
        m=json.loads((work/"run.json").read_bytes())["metrics"]
        a,_=m["route_qpc_bounds_ns"]
        _,hosts,_=BUNDLE["read_capture"](work/"cadence.bin.gz")
        clock=next(t for f,t,ok,*_ in hosts if ok and f>m["first_present"] and t>a)
        shifted=[(clock-100,clock+100,*r[2:]) for r in rows]
        (work/"binding-audit.bin.gz").write_bytes(gzip.compress(data[:16]+b"".join(ROW.pack(*r) for r in shifted)))
        with patch.dict(BUNDLE,point_rows=lambda path,exe: ([(clock,0,102,(1,))],lambda pc:"bind_resources",None)):
            summary=summarize(work)
        assert summary["joins"]["owner samples"]==3 and summary["joins"]["spans a delivery boundary"]==3
        assert "address observed / equal view, holder, registration and ranges" in summary["by_site"]["texture table row"]
        assert "CPU sample" in summary["by_site"]["graphics/compute binding"]
    print("Native recorder, archive parsing, clock/fence join, group labels and truncated-input check passed.")
