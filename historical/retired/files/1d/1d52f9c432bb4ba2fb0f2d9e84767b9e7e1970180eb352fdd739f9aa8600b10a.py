"""Offline format and opt-in flush checks for the next recorder."""
import runpy
import subprocess
from pathlib import Path


HERE = Path(__file__).resolve().parent
s = runpy.run_path(str(HERE/"score_waits.py"))
head, row = (s[k] for k in ("HEADER","ROW"))
blob = head.pack(b"NX2WAIT\0",3,3) + row.pack(10,77,1,12,24,501,0,504,500)
blob += row.pack(10,77,3,12,25,502,89,501,500) + row.pack(11,99,5,40,40,509,509,0,0)
score = s["score"](blob,[(10,0),(11,30),(12,60)],[(11,40)])
assert score["scoped_waits"] == {"completed_fence":1,"completed_fence_handed_before_entry":1,"descriptor_prefix":1}
assert score["longest_waits"][0]["app_frame"] == 11 and score["longest_waits"][0]["matching_present_fence"] == 509
assert score["longest_waits"][0]["point"] == 89
assert score["scoped_present_fences"] == 1
for malformed in (blob[:-1], blob[:12], blob.replace(b"NX2WAIT",b"unknown")):
    try:
        s["score"](malformed,[(10,0),(11,30),(12,60)],[(11,40)])
    except ValueError:
        pass
    else:
        raise AssertionError("accepted malformed bounded wait capture")
source = HERE.parents[1]/"resource-core-hybrid-player-precision-graph/offline/followup/runtime/vk_exec.c"
text = source.read_text(encoding="utf-8")
start = text.index("static void named_worker_report_at_frame(")
end = text.index("\n}\n",start)+2
fn = text[start:end]
assert "RT_TRACE_PERF" not in fn
test = r"""
#include <stdint.h>
#include <assert.h>
static int vk_exec_named_worker_coverage_enabled;
static int reports;
static void named_worker_report(void) { ++reports; }
"""
test += fn + r"""
int main(void) {
    named_worker_report_at_frame(1,60);
    assert(!reports);
    vk_exec_named_worker_coverage_enabled = 1;
    named_worker_report_at_frame(0,60);
    named_worker_report_at_frame(1,59);
    assert(!reports);
    named_worker_report_at_frame(1,60);
    named_worker_report_at_frame(1,60);
    named_worker_report_at_frame(1,119);
    assert(reports == 1);
    named_worker_report_at_frame(1,120);
    assert(reports == 2);
    return 0;
}
"""
c = HERE/"check_followup_flush.c"
exe=c.with_suffix(".exe")
c.write_text(test,encoding="utf-8")
clang=Path.home()/"AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"
subprocess.run([str(clang),"-std=gnu17","-O2",str(c),"-o",str(exe)],check=True)
subprocess.run([str(exe)],check=True)
print("Bounded publication join layout, malformed input, and independent clean worker flush check passed.")
