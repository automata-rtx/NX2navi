"""Verify frame-hold decisions, their wire representation and the slow-present report without a window."""
from pathlib import Path
import json
import os
from struct import pack
import subprocess
import sys
import tempfile

suite = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(suite))
from diagnose import BUNDLE, skips, summarize
from match_skips import held_hitches

src = suite / "source/runtime"
flags = suite.parents[2] / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
cc = Path(json.loads(flags.read_bytes())["compile"]["vk_exec.c"][0])
env = {**os.environ, "PATH": str(cc.parent) + os.pathsep + os.environ["PATH"]}
text = (src / "vk_backend.c").read_text()
cadence = (src / "route_cadence.inc").read_text()
header = (src / "route_cadence.h").read_text()
with tempfile.TemporaryDirectory(dir=suite / "tests") as work:
    path = Path(work)
    check = path / "skip.c"
    check.write_text("""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
static int loading, rt_trace;
#define RT_TRACE_PRESENT 1
#define rt_log(...) ((void)0)
static uint64_t kern_now_ns(void) { return 1000; }
static int cfg_int(const char *key) { (void)key; return 200; }
static int vk_exec_pool_loading(void) { return loading; }
static int vk_dlssg_active(void) { return 0; }
""" + header[header.index("enum { CAD_SKIP"):header.index("void route_cadence_skip")] +
        text[text.index("#define RESIZE_HOLD"):text.index("// The present after the frame count")] +
        cadence[cadence.index("static const char *route_cadence_path;"):cadence.index("static uint32_t route_cadence_closed")] + """
int main(void) {
    route_cadence_path = "cadence";
    int held = frame_hold(0, 1, 10);
    assert(held == CAD_SKIP_RESIZE);
    route_cadence_skip(10, held, 0);
    for (unsigned i=1; i<RESIZE_HOLD; ++i) assert(frame_hold(0,0,10+i) == held);
    loading = 1;
    held = frame_hold(0,0,20); assert(held == CAD_SKIP_LOADING); route_cadence_skip(20,held,0);
    loading = 0;
    held = frame_hold(2,0,21); assert(held == CAD_SKIP_PENDING_DRAWS); route_cadence_skip(21,held,2);
    assert(!frame_hold(0,0,22));
    route_skip_write();
}
""")
    exe = path / "skip.exe"
    subprocess.run([cc, "-std=gnu11", "-O2", check, "-o", exe], check=True, env=env)
    subprocess.run([exe], cwd=path, check=True, env=env)
    records = skips((path / "cadence.skips").read_bytes())
    assert records == {10:("resize hold",0), 20:("area loading hold",0), 21:("pending draws hold",2)}
fields = BUNDLE["WORK"][:-2] + BUNDLE["EXTRA"] + BUNDLE["PRECISION"]
app = [tuple([f, f * 1000] + [0] * 10 + [1_000_000]*len(fields) + [3440,1440]) for f in range(19,25)]
host = [(19,100,1), (22,180,0), (24,200,1)]
metrics = dict(first_present=19, last_present=24, missed_app_ids=[20,21,22,23],
               diagnostics={"observed_scene_gbuffer_candidates": {}})
summary = summarize(app, host, records, metrics)
assert summary["missed_reasons"] == {"area loading hold":1, "pending draws hold":1,
                                     "unsuccessful host call":1, "no recorded disposition":1}
assert all(v == 5 for v in summary["worst"]["mean_associated_work_ms"].values())
shows = [(f,t,1) for f,t in ((16,0),(17,10),(18,20),(19,30),(23,80),(24,90))]
assert held_hitches(shows, records, 16, 24)[0]["held_frames"] == [21]
assert not held_hitches(shows, {20:records[20]}, 16, 24)
try:
    skips(pack("<8sII", b"NX2SKP1", 2, 0))
except ValueError:
    pass
else:
    raise AssertionError("Accepted a truncated skip trace")
print("Frame decisions, binary recording, missed-presentation joins and tail accounting passed.")
