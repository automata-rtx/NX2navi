"""Check the pinned resolver and visit cache against existing native custody fixtures."""
import ctypes
import hashlib
import json
import os
from pathlib import Path
import runpy
from statistics import median
import subprocess
import tempfile

from prepare import HERE, MATCH, SAMPLE, OUT, prepare


REFERENCE = runpy.run_path(str(MATCH / "named-proof-history/tests/check_history.py"))
DEFINITION = REFERENCE["BASE"]["definition"]


def setup(out):
    REFERENCE["prepare"](out)
    production = (MATCH / "writer-growth/source/runtime/native_sample_origin.inc").read_text()
    header = out / "group-selection.h"
    text = header.read_text()
    base = DEFINITION(SAMPLE.read_text(), "vk_texture_table_selection_unchanged_locked")
    candidate = DEFINITION((OUT / SAMPLE.name).read_text(), "vk_texture_table_selection_unchanged_locked")
    boundary = text.index("static int named_table_shared_choice")
    header.write_text(text[:boundary] +
        base.replace("vk_texture_table_selection_unchanged_locked", "ordinary_selection") +
        '\n#include "texture_address_visit_cache.inc"\n' + candidate + "\n", encoding="utf-8")

    resolver_header = out / "original_resolver.h"
    resolver = (REFERENCE["BASE"]["NATIVE"] / resolver_header.name).read_text()
    name = "slot_resident_choice"
    resolver = resolver.replace(DEFINITION(resolver, name), DEFINITION(production, name))
    resolver_header.write_text(resolver, encoding="utf-8")

    fixture = out / "fixture.c"
    text = fixture.read_text()
    text = text.replace('static uint64_t authority = 41, source_serial = 1;',
        'static uint64_t authority = 41, source_serial = 1;\nstatic unsigned change_authority_during_check;')
    text = text.replace("    return authority;",
        "    if (change_authority_during_check && !--change_authority_during_check) ++authority;\n    return authority;")
    text = text.replace('#include "history_cases.inc"', '#include "visit_cases.inc"')
    text = text.replace('int main(void) {\n    history_cases();\n    mapping_cases();',
        'int main(int argc, char **argv) {\n'
        '    if (argc > 1) return visit_benchmark(argv[1]);\n'
        '    visit_differential();')
    fixture.write_text('#include <windows.h>\n' + text, encoding="utf-8")


def main():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    prepare()
    recipe = runpy.run_path(str(HERE.parent / "build_pair.py"))
    _, _, _, _, _, _, commands, _, _, _, _, _ = recipe["wip_inputs"]()
    compiler = Path(commands["vk_exec.c"][0])
    with tempfile.TemporaryDirectory(dir=HERE) as temp:
        out = Path(temp)
        setup(out)
        includes = (out, HERE, OUT, REFERENCE["BASE"]["HERE"], REFERENCE["BASE"]["NATIVE"],
                    MATCH / "root-reuse/source/runtime", MATCH / "named-custody/source/runtime")
        flags = [str(compiler), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-Wno-unused-function", "-Wno-unused-variable", "-Wno-unused-but-set-global",
                 "-DBASELINE_ONLY=0", *(f"-I{p}" for p in includes), str(out / "fixture.c"),
                 str(MATCH / "root-reuse/source/runtime/fresh_deps.c")]
        env = {**os.environ, "PATH": str(compiler.parent) + os.pathsep + os.environ["PATH"],
               "TEMP": temp, "TMP": temp}
        check = out / "checked.exe"
        fast = out / "measure.exe"
        subprocess.run([*flags, "-fsanitize=undefined", "-fsanitize-trap=all", "-o", str(check)], env=env, check=True)
        subprocess.run([str(check)], env=env, check=True)
        subprocess.run([*flags, "-o", str(fast)], env=env, check=True)
        measured = {}
        for shape in ("kokiri-alias", "field-alias", "kokiri-exact", "field-exact", "all-miss"):
            replicates = []
            for trial in range(7):
                lines = subprocess.check_output([str(fast), f"{shape}/{trial & 1}"], env=env, text=True).splitlines()
                replicates.append({row.split()[0]: [float(v) for v in row.split()[1:]] for row in lines})
            measured[shape] = {
                name: {"elapsed_ms": median(t[name][0] for t in replicates),
                       "resolver_calls": int(replicates[0][name][1]), "rows": int(replicates[0][name][2])}
                for name in ("ordinary", "candidate")
            }
    report = {"sources": {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(OUT.iterdir())},
              "checks": "sanitized real selector and native hold fixture; changed topology, epochs, custody and collisions",
              "limitation": "Actual WIP27 resolver and candidate predicates with fixture registry, address hash and locks.",
              "measured": measured}
    (HERE / "headless-receipt.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report["measured"]))


if __name__ == "__main__":
    main()
