"""Compile and exercise the exact retained-prefix capture and apply bodies."""

import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parent
source = (ROOT / "lane/runtime/texture_table_draw.inc").read_text()


def section(start, end):
    offset = source.index(start)
    return source[offset:source.index(end, offset)]


types = section("typedef struct {", "struct TextureTableRefresh")
capture = (section("static void named_table_base_release", "static void named_table_projection_changed") +
           section("static NamedTableBase *named_table_base_capture", "static void named_table_collect_retired"))
lookup = section("static const NamedTableBaseCell *named_table_prefix_cell", "static int named_table_resolve(")
(ROOT / "prefix_types.inc").write_text(types)
(ROOT / "prefix_under_test.inc").write_text(capture + lookup)
fixture = ROOT / "prefix_fixture.c"
exe = ROOT / "prefix_fixture.exe"
subprocess.run([sys.argv[1], "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", str(fixture), "-o", str(exe)],
               check=True)
legacy, indexed, no_allocation = [json.loads(subprocess.check_output([str(exe), mode])) for mode in ("0", "1", "2")]
for observed in (indexed, no_allocation):
    assert observed["signatures"] == legacy["signatures"], observed
    assert observed["proof_calls"] == legacy["proof_calls"], observed
assert indexed["trace_config_calls"] == 1, indexed
assert legacy["trace_config_calls"] == no_allocation["trace_config_calls"] > 25_000
print(json.dumps([legacy, indexed, no_allocation], indent=2))
