"""Verify the exact native acquire and table ownership key against the former two-lock path."""

import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parent
BASE = ROOT.parent / "resource-core-hybrid-player-prefix-index/inputs/runtime"
LANE = ROOT / "lane/runtime"


def section(path, first, last):
    source = path.read_text()
    start = source.index(first)
    return source[start:source.index(last, start)]


native = section(LANE / "vk_native_custody_memory.inc",
                 "VkNativeImageHold *vk_native_image_hold_selected_generation", "int vk_native_image_hold_retired")
view = section(LANE / "texture_table_view_hold.inc", "struct VkTextureTableViewHold", "void vk_texture_table_view_hold_retain")
old = section(BASE / "texture_table_view_hold.inc", "VkTextureTableViewHold *vk_texture_table_view_hold_locked",
              "void vk_texture_table_view_hold_retain")
old = old.replace("vk_texture_table_view_hold_locked", "legacy_view_hold_locked", 1)
(ROOT / "native_generation_under_test.inc").write_text(native + view + old)
fixture = ROOT / "native_generation_fixture.c"
exe = ROOT / "native_generation_fixture.exe"
subprocess.run([sys.argv[1], "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", str(fixture), "-o", str(exe)],
               check=True)
old, new = [json.loads(subprocess.check_output([str(exe), mode])) for mode in ("0", "1")]
assert old["signature"] == new["signature"], (old, new)
assert old["lock_acquisitions"] - new["lock_acquisitions"] == 5, (old, new)
print(json.dumps([old, new]))
