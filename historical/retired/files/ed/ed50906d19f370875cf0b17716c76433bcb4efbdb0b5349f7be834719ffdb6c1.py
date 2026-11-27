"""Verify unregistered short diagnostic selectors with the frozen C configuration reader."""
from hashlib import sha256
import json
from pathlib import Path
import re
import subprocess
import sys


OUT = Path(__file__).resolve().parent
STAGE = Path(sys.argv[1]).resolve(strict=True)
source = STAGE / "baseline-43768105/runtime/cfg.c"
manifest = json.loads((STAGE / "input-manifest.json").read_bytes())
assert sha256(source.read_bytes()).hexdigest() == manifest["effective_source_inputs"]["runtime/cfg.c"]
cfg = source.read_text(encoding="utf-8")
start = cfg.index("static const char *cfg_value_now(const char *name) {")
reader = cfg[start:cfg.index("// Lookup memo.",start)]
bool_fn = re.search(r"^int cfg_bool\(.*\}$", cfg, re.M).group()
probe = STAGE / "inputs/runtime/vk_exec_span_trace.inc"
probe = probe.read_text(encoding="utf-8")
start = probe.index("int vk_exec_span_trace_enabled(void) {")
end = probe.index("\n}",start)+2
cadence = (STAGE / "baseline-43768105/runtime/route_cadence.inc").read_text(encoding="utf-8")
declarations = set(re.findall(r'cfg_bool\("(NX2NAVI_ROUTE_CADENCE_[A-Z_]+)"\)',cadence))
harness = (STAGE.parent / "resource-core-hybrid-combined-on-cadence/gameplay/run_field_foreground.py").read_text(encoding="utf-8")
settings = harness[harness.index('settings.update(EXEC_SPAN_TRACE='):]
settings = settings[:settings.index('settings.pop("VK_VALIDATION", None)')]
assert declarations == {"NX2NAVI_"+name for name in re.findall(r'(ROUTE_CADENCE_[A-Z_]+)="0"',settings)}
assert 'EXEC_SPAN_TRACE="1"' in settings

fixture = OUT / "span_config_fixture.c"
fixture.write_text(r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { const char *def; } CfgMeta;
#define cfg_get_now getenv
static const CfgMeta *cfg_meta(const char *name) { (void)name; return NULL; }
__attribute__((noreturn)) static void rt_fatal(const char *text, const char *name) { fprintf(stderr,text,name); exit(70); }
''' + reader + '\n#define cfg_value cfg_value_now\n' + bool_fn + '\n' + probe[start:end] + r'''
int main(void) {
    assert(vk_exec_span_trace_enabled());
    assert(!cfg_bool("NX2NAVI_ROUTE_CADENCE_GPU"));
    assert(!cfg_bool("NX2NAVI_ROUTE_CADENCE_WORK"));
    puts("Exact cfg and probe resolved span=1, cadence GPU=0 and work=0.");
}
''', encoding="utf-8")
clang = Path.home() / "AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"
binary = fixture.with_suffix(".exe")
subprocess.run([clang, "-std=gnu17", "-Wall", "-Werror", fixture, "-o", binary], check=True)
subprocess.run([binary], env={**__import__("os").environ, "NX2NAVI_EXEC_SPAN_TRACE":"1",
               "NX2NAVI_ROUTE_CADENCE_GPU":"0", "NX2NAVI_ROUTE_CADENCE_WORK":"0"}, check=True)
