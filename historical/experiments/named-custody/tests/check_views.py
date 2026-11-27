"""Compare producer-published custody with the former per-address typed walk."""
import ctypes
import json
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[4]
match = root / "build/triforce-match"
lane = match / "named-custody"
source = lane / "source/runtime"
old = (match / "replay-suite/source/runtime/texture_table_direct.h").read_text()
new = (source / "texture_table_direct.h").read_text()
case = Path(__file__).with_name("custody_views.c").read_text()
case = case.replace("/* BASE_DIRECT */", old.replace("#pragma once", "")
                    .replace("TextureTableDirectViews", "BaselineDirectViews")
                    .replace("texture_table_direct_views", "baseline_direct_views"))
case = case.replace("/* PUBLISHED_DIRECT */", new.replace("#pragma once", ""))
install = (source / "texture_table_draw.inc").read_text()
assert install.index("if (direct) direct = texture_table_direct_view_append") < install.index("if (same_binding && old == view->hold)")
assert "if (!selected.image) selected = texture_table_direct_views" in install
assert "memset(named_table.direct_views, 0, sizeof named_table.direct_views);" in install
manifest = json.loads((root / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json").read_bytes())
clang = next(Path(name) for name in manifest["toolchain"] if Path(name).name == "clang.exe")
env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
if os.name == "nt":
    ctypes.windll.kernel32.SetErrorMode(0x8003)
with tempfile.TemporaryDirectory(dir=lane) as location:
    env.update(TEMP=location, TMP=location)
    c = Path(location) / "custody_views.c"
    target = c.with_suffix(".exe")
    c.write_text(case)
    subprocess.run([str(clang), "-std=gnu17", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    "-fsanitize-trap=undefined",
                    str(c), "-o", str(target)], env=env, check=True)
    subprocess.run([str(target)], env=env, check=True)
