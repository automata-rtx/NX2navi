"""Run the exact named-table install function against an in-memory descriptor ring."""

import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parent
TABLE = Path(sys.argv[2]) if len(sys.argv) > 2 else ROOT / "lane/runtime/texture_table_draw.inc"

source = TABLE.read_text()
start = source.index("typedef struct {\n    uint64_t next_frame, full, default_checks")
end = source.index("static void named_table_bind", start)
helper = ""
if "static int named_table_delta_trace_on(void)" in source:
    helper_start = source.index("static int named_table_delta_trace_on(void)")
    helper = source[helper_start:source.index("static NamedTableBase *named_table_base_capture", helper_start)]
fixture = ROOT / "delta_fixture.c"
generated = ROOT / "delta_under_test.inc"
feature = "#define TEST_OMITTED_KINDS 1\n" if "default_kind_checks_skipped" in source else ""
generated.write_text(feature + helper + source[start:end])
exe = ROOT / "delta_fixture.exe"
subprocess.run([sys.argv[1], "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", str(fixture), "-o", str(exe)],
               check=True)
results = [json.loads(subprocess.check_output([str(exe), mode])) for mode in ("0", "1")]
legacy, delta = results
assert legacy["projection"] == delta["projection"], results
assert legacy["synthetic_repeat_writes"] == 130048 and delta["synthetic_repeat_writes"] == 0, results
assert legacy["sparse_replace_writes"] > delta["sparse_replace_writes"], results
if "default_kind_checks_skipped" in source:
    assert legacy["omitted_kind_checks"] == 0
    assert delta["omitted_kind_checks"] == 43 * 32768, results
print(json.dumps(results))
