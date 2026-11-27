from pathlib import Path
import subprocess

here = Path(__file__).resolve().parent
base = here.parent
def fragment(source, target, first, after):
    impl = (base / "lane/runtime" / source).read_text()
    start = impl.index(first)
    end = impl.index(after, start)
    (here / target).write_text(impl[start:end].strip() + "\n", encoding="utf-8")

fragment("vk_usnap.c", "production_arena_release.inc", "void vk_regular_snapshot_retain(", "static void arena_done")
fragment("vk_texture_uses.h", "production_batch.inc", "uint64_t vk_regular_buffer_execute_use(",
         "static void texture_native_uses_release")
fragment("vk_sync.c", "production_progress.inc", "static int regular_capacity_ready(", "int vk_sync_fence_wait(")
clang = Path.home() / "AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"
exe = here / "buffer_read_check.exe"
subprocess.run([str(clang), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2",
    "-I", str(base / "lane/runtime"), str(here / "buffer_read_check.c"), "-o", str(exe)], check=True)
subprocess.run([str(exe)], check=True)
