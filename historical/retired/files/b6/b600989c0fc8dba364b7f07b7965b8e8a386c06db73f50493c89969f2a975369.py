from hashlib import sha256
import json
from pathlib import Path
import subprocess
import sys
from zipfile import ZipFile

here = Path(__file__).resolve().parent
stage = here.parent
parent = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else stage.parent / "resource-core-hybrid-10c"
proof = json.loads((parent / "verified-build.json").read_text())
manifest_bytes = (parent / "input-manifest.json").read_bytes()
assert sha256(manifest_bytes).hexdigest() == proof["input_manifest_sha256"]
manifest = json.loads(manifest_bytes)
archive = parent / "source-overlay.zip"
assert sha256(archive.read_bytes()).hexdigest() == proof["archive_sha256"]
baseline = parent / ("baseline-" + manifest["parent_exe_sha256"][:8]) / "runtime"
if not baseline.is_dir():
    baseline = parent / "baseline/runtime"


def selected(name):
    runtime_name = f"runtime/{name}"
    with ZipFile(archive) as sources:
        data = sources.read(runtime_name) if runtime_name in manifest["source_overlay"] else (baseline / name).read_bytes()
    expected = (manifest["source_overlay"] if runtime_name in manifest["source_overlay"] else manifest["effective_source_inputs"])[runtime_name]
    assert sha256(data).hexdigest() == expected
    return data


baseline_registry = selected("resource_core_registry.c").decode("utf-8")
if "RcRegistryResult rc_registry_retire_registration(" not in baseline_registry:
    anchor = "typedef struct { uint64_t object, end; int gone; } Finalize;"
    assert baseline_registry.count(anchor) == 1
    retirement = (stage / "retire_registration.inc").read_text()
    baseline_registry = baseline_registry.replace(anchor, retirement + "\n\n" + anchor)
registry = here / "resource_core_registry.c"
registry.write_text(baseline_registry, encoding="utf-8")
for header in ("resource_core_observation.h", "resource_core_registry.h"):
    (here / header).write_bytes(selected(header))
clang = Path.home() / "AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"
exe = here / "registration_check.exe"
subprocess.run([str(clang), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-DRC_REGISTRY_SINGLE_THREADED",
    "-I", str(here), "-I", str(baseline), "-I", str(stage), str(registry), str(here / "registration_check.c"), "-o", str(exe)], check=True)
subprocess.run([str(exe)], check=True)

projection = (stage / "texture_table_draw.inc").read_text()


def between(start, end):
    return projection[projection.index(start):projection.index(end)]


header = (stage / "vk_texture_table.h").read_text()
at = header.index("enum {\n    VK_TEXTURE_TABLE_MATERIAL")
parts = header[at:header.index("};", at) + 2] + "\n"
parts += between("typedef struct {", "static PlatMutex named_table_planning")
parts += between("static void named_table_dirty(", "static void named_table_collect_retired(")
parts += between("static void named_table_release_cell(", "static void named_table_refresh_release(")
parts += between("static void named_table_retry_save(", "static VkImageView named_table_default(")
parts += """
static unsigned resolved;
static int named_table_resolve(const VkTextureTableCut *cut, VkExec *ex, uint32_t kinds, TextureTableCell *cell, int *budget) {
    assert(budget && *cut == 1 && ex->dc && kinds == 4 && cell->id == 19);
    if (++resolved == 1) return VK_TEXTURE_SAMPLE_DEFERRED;
    cell->resolved_view = 1;
    return VK_TEXTURE_SAMPLE_READY;
}
"""
parts += between("static int named_table_resolve_pending(", "static int named_table_watch_ready(")
parts += between("static void named_table_schedule_pending(", "// Planning serializes")
draw_sample = (stage / "frontend/runtime/vk_cpu_sample_draw.inc").read_text()
start = draw_sample.index("static void cpu_sample_draw_end_attempt(")
parts += draw_sample[start:draw_sample.index("static int cpu_sample_bind_locked(", start)]
(here / "publication_parts.inc").write_text(parts, encoding="utf-8")
exe = here / "publication_check.exe"
subprocess.run([str(clang), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(baseline),
    str(here / "publication_check.c"), "-o", str(exe)], check=True)
subprocess.run([str(exe)], check=True)
