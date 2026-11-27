"""CPU-only checks of the exact native graphics scratch layout and scene custody."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from bind_recipe_check import function

RUNTIME = HERE.parent / "runtime"


def section(source, first, following):
    start = source.index(first)
    return source[start:source.index(following, start + len(first))]


def main():
    cc = os.environ.get("CC") or shutil.which("clang")
    if not cc:
        raise SystemExit("Clang is required (set CC)")
    clang = Path(shutil.which(cc) or cc).resolve()
    vma = Path(os.environ.get("VMA_INCLUDE", clang.parent.parent / "include" / "vma"))
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ.get("PATH", ""))
    draw = (RUNTIME / "vk_exec_draw.c").read_text(encoding="utf-8")
    defines = "\n".join(line for line in draw.splitlines() if line.startswith(
        ("#define MAX_BINDINGS ", "#define CHUNK_BYTES ", "#define SUPPORT_BYTES ", "#define NVN_STAGE_")))
    owners = section(draw, "// ---- resources of one command buffer", "typedef struct {\n    VkPipelineLayout layout;")
    provider = section(draw, "static unsigned scratch_detach_spares(", "static void cb_finish(")
    functions = "\n".join(function(draw, name) for name in (
        "cb_finish", "cb_done", "cb_cancel", "cb_res", "nvn_stage_of", "graphics_payload_align",
        "graphics_payload_demand_at", "graphics_payload_demand", "graphics_payload_fit", "graphics_payload_view", "c0_table", "c0_ssbo_base",
        "vk_c0_fill", "support_in", "support_fill", "support_descriptor", "update_current", "update_slab_create",
        "scratch_placement_fits", "update_publish", "scratch_slabs_useful", "vk_exec_draw_update_prefix_completed",
    ))
    graphics = section(draw, "// ---- required graphics payload preparation",
                       "// ---- complete ordered output declarations")

    mfb_types = section(draw, "typedef struct MfbCs MfbCs;", "static VkExecGraphicsResult mfb_draw_prepare(")
    phase_first = draw.index("typedef struct {\n    const GfxShader *shader;\n    VkPipeline pipeline;")
    mfb_types = draw[phase_first:draw.index("typedef struct MfbCs MfbCs;", phase_first)] + mfb_types
    with tempfile.TemporaryDirectory(prefix="graphics-draw-payload-") as directory:
        work = Path(directory)
        (work / "mfb_payload_types_under_test.h").write_text(mfb_types, encoding="utf-8")
        (work / "graphics_payload_types_under_test.h").write_text(defines + "\n" + owners, encoding="utf-8")
        (work / "graphics_payload_under_test.h").write_text(
            provider + "\n" + functions + "\n" + graphics, encoding="utf-8")
        for compiled in (0, 1):
            exe = work / ("check.exe" if os.name == "nt" else "check")
            subprocess.run([str(clang), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=undefined", "-fsanitize-trap=undefined",
                            f"-DNX2NAVI_PREP_COMPILED_RESOLVE={compiled}", "-I", str(RUNTIME),
                            "-I", str(vma), "-I", str(work), str(HERE / "graphics_draw_payload_check.c"),
                            str(RUNTIME / "vk_bind_recipe.c"), "-o", str(exe)], env=env, check=True)
            subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
