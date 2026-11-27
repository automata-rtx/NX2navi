"""Exercise the actual early prepared resolver with controlled memory and texture providers."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


def function(source, name):
    match = re.search(r"^static [^\n]*\b" + name + r"\([^;{]*\)\s*\{", source, re.M)
    if not match:
        raise ValueError(f"Production function {name} missing")
    start = match.end() - 1
    depth = 1
    end = start + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end] + "\n"


def main():
    tests = Path(__file__).resolve().parent
    candidate = tests.parents[1]
    parent = candidate.with_name("writer-growth")
    work = candidate / "binding-check"
    runtime = work / "runtime"
    shutil.copytree(parent / "source/runtime", runtime, dirs_exist_ok=True)
    source = tests.parent / "runtime"
    for path in source.iterdir():
        if path.is_file():
            shutil.copy2(path, runtime / path.name)

    draw = (runtime / "vk_exec_draw.c").read_text(encoding="utf-8")
    prepared = (runtime / "vk_bind_prepared.h").read_text(encoding="utf-8")
    names = (
        "prepared_buffer", "prepared_handle", "prepared_count", "prepared_buffer_valid",
        "prepared_op_check", "prepared_changed", "prepared_refresh_record", "prepared_stamp",
        "prepared_stamp_equal", "prepared_texture_reusable", "prepared_texture_receipt",
        "prepared_group_valid", "prepared_op_inputs_equal", "prepared_census_adjust",
        "prepared_renew_member", "prepared_try_renew", "prepared_seal",
        "prepared_resolve_read_only", "prepared_resolve",
    )
    sys.path.insert(0, str(candidate.parents[2] / "tools"))
    from check_content import GENERATED_MARKER
    marker = GENERATED_MARKER.decode() if isinstance(GENERATED_MARKER, bytes) else GENERATED_MARKER
    declarations_only = draw[:draw.index("static void prepared_stats_flush")]
    declarations_only = declarations_only.replace('#include "vk_fallback_report.inc"\n', "")
    prologue = f"// {marker}\n" + declarations_only
    draw_names = ("support_in", "in_fbl")
    prologue += "\n".join(function(draw, name) for name in draw_names)
    declarations = "#include \"prepared_read_only_providers.h\"\n"
    flag_names = ("PREP_LIVE", "PREP_BUFFER_MISS", "PREP_TEXTURE_CERTIFICATE")
    starts = [prepared.index("enum { " + name) for name in flag_names]
    flags = "\n".join(prepared[start:prepared.index(";", start) + 1] for start in starts)
    start = prepared.index("typedef void (*PreparedOp)")
    operation = prepared[start:prepared.index(";", start) + 1]
    implementation = "\n".join(function(prepared, name) for name in names)
    (work / "prepared_read_only_under_test.h").write_text(
        "\n".join((prologue, declarations, flags, operation, implementation)), encoding="utf-8")

    cc = Path(sys.argv[1]).resolve()
    env = {**os.environ, "PATH": str(cc.parent) + os.pathsep + os.environ.get("PATH", "")}
    for compiled in ("0", "1"):
        exe = work / f"prepared_read_only_{compiled}.exe"
        subprocess.run([
            str(cc), "-std=gnu11", "-O2", "-fsanitize=undefined", "-fsanitize-trap=all",
            f"-DNX2NAVI_PREP_COMPILED_RESOLVE={compiled}", "-I", str(cc.parent.parent / "include/vma"),
            "-I", str(tests), "-I", str(work), "-I", str(runtime),
            str(tests / "prepared_read_only_check.c"), str(runtime / "vk_bind_recipe.c"), "-o", str(exe),
        ], env=env, check=True)
        print(f"NX2NAVI_PREP_COMPILED_RESOLVE={compiled}", flush=True)
        subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
