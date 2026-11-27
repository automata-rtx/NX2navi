"""Run the production address history against the independent ordinary resolver."""

import json
import os
from pathlib import Path
import runpy
import subprocess


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
LIVE = HERE.parent / "source/runtime"
BASE = runpy.run_path(str(MATCH / "named-address-proof/tests/check_groups.py"))


def prepare(out):
    BASE["prepare"](out, True)
    source = (LIVE / "texture_table_sample.inc").read_text()
    capture = BASE["definition"]
    prior = out / "group-selection.h"
    text = prior.read_text(encoding="utf-8")
    names = ("named_table_shared_choice", "named_table_use_shared", "named_table_selection_unchanged",
             "vk_texture_table_selection_unchanged_locked", "vk_texture_table_selection_history_locked")
    definitions = [capture(source, name) for name in names]
    actual = definitions[0] + '\n#include "texture_mapping_observe.inc"\n#include "texture_address_history.inc"\n'
    actual += "\n".join(definitions[1:])
    prior.write_text(text.replace(capture(text, "vk_texture_table_selection_unchanged_locked"), actual), encoding="utf-8")
    history_fixture = out / "fixture.c"
    fixture_text = history_fixture.read_text(encoding="utf-8")
    stub = "static uint64_t authority = 41, source_serial = 1;\n"
    stub += "static uint64_t vk_texture_table_source_serial_locked(void) { return source_serial; }\n"
    fixture_text = fixture_text.replace("static uint64_t rc_registry_authority_epoch(",
                                        stub + "static uint64_t rc_registry_authority_epoch(")
    if fixture_text.count("    return 41;") != 1:
        raise ValueError("Fixture authority witness changed")
    fixture_text = fixture_text.replace("    return 41;", "    return authority;")
    fixture_text = fixture_text.replace("int main(void) {", '#include "history_cases.inc"\n\nint main(void) {\n    history_cases();\n    mapping_cases();')
    history_fixture.write_text(fixture_text, encoding="utf-8")
    # The old group setup remains in the fixture for the reused resolver/custody cases only.
    group = MATCH / "named-address-proof/source/runtime/texture_table_groups.inc"
    (out / group.name).write_text(BASE["MARKER"] + group.read_text().replace('rt_knob("TEXTURE_TABLE_ADDRESS_GROUPS", "0")', "1"))


def main():
    out = HERE / "compiled"
    prepare(out)
    manifest = BASE["ROOT"] / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
    compiler = Path(json.loads(manifest.read_bytes())["compile"]["vk_exec.c"][0])
    env = {**os.environ, "PATH": str(compiler.parent) + os.pathsep + os.environ["PATH"], "TEMP": str(out), "TMP": str(out)}
    includes = (out, HERE, LIVE, BASE["HERE"], BASE["NATIVE"], BASE["BASE"] / "source/runtime",
                MATCH / "named-custody/source/runtime")
    exe = out / "history.exe"
    subprocess.run([str(compiler), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                    "-Wno-unused-variable", "-Wno-unused-but-set-global", "-fsanitize=undefined", "-fsanitize-trap=all",
                    "-DBASELINE_ONLY=0", *(f"-I{p}" for p in includes), str(out / "fixture.c"),
                    str(BASE["BASE"] / "source/runtime/fresh_deps.c"), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
