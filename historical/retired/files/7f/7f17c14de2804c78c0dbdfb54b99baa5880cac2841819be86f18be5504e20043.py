"""Compile the exact new helper bodies and compare them with the frozen behavior."""
import argparse
from pathlib import Path
import subprocess


OUT = Path(__file__).resolve().parent
STOCK = OUT.parents[1] / "resource-core-hybrid-player-partial-prefix/inputs/runtime"
WORKTREE = OUT.parents[2]
CLANG = Path.home() / "AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"


def take(path, first, last):
    data = path.read_text(encoding="utf-8")
    start = data.index(first)
    return data[start:data.index(last, start)]


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--runtime", type=Path, default=OUT.parent / "lane/runtime")
    root = cli.parse_args().runtime
    watch = root / "vk_native_custody_memory.inc"
    publication = root / "vk_texture_uses.h"
    plane = root / "vk_native_image_plane_memory.inc"
    memory = root / "memory.c"
    reference = take(STOCK / "memory.c", "typedef struct {\n    uint64_t lo, hi, mapping, protection;",
                     "// A result recorded")
    fixture = (OUT / "check_complement.c").read_text(encoding="utf-8")
    changes = {
        "NATIVE_WATCH": take(root / "vk_native_custody.h", "typedef struct VkNativeRetireWatch", "// The caller retains"),
        "NATIVE_QUERY": take(watch, "int vk_native_image_hold_retired(", "int vk_native_physical_image_write("),
        "NATIVE_NOTIFY": take(watch, "static void native_image_retire_changed(", "int vk_native_image_busy("),
        "NATIVE_DETACH": take(watch, "static VkNativeImageHold *native_image_detach(", "void vk_defer_image_owned_view("),
        "NATIVE_PUBLICATION": take(publication, "static int texture_publication_watch_reserve(",
                                  "static void texture_publication_update_selected("),
        "NATIVE_RETIRED": take(publication, "int vk_texture_publication_has_retired(",
                              "static int texture_publication_entry_retired("),
        "PLANE_INDEX": take(plane, "static void placed_plane_index_add(", "static void native_plane_forget("),
        "PLANE_WRITE": take(plane, "static int placed_overlap(", "int vk_native_transfer_custody_pair(") +
                       take(plane, "static void placed_peer_written(", "static void placed_unknown_write_locked("),
        "WRITABLE_BEFORE": (reference.replace("CpuResultWritableRun", "OldRun")
                                      .replace("cpu_result_native_writable", "old_writable")
                                      .replace("cpu_result_writable", "old_receipts")),
        "WRITABLE_AFTER": take(memory, "typedef struct {\n    uint64_t lo, hi, mapping, protection;", "// A result recorded"),
    }
    for key, data in changes.items():
        slot = f"/* {key} */"
        assert fixture.count(slot) == 1, key
        fixture = fixture.replace(slot, data)
    source = OUT / "check_complement.generated.c"
    binary = source.with_suffix(".exe")
    source.write_text(fixture, encoding="utf-8")
    subprocess.run([CLANG, "-std=gnu17", "-O2", "-Wall", "-Werror", "-I", WORKTREE / "runtime",
                    source, "-o", binary], check=True)
    subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
