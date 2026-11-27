"""Check the production owner, retirement collector, and recording batch with stubbed Vulkan calls."""

import os
from pathlib import Path
import re
import subprocess


root = Path(__file__).resolve().parent
lane = root / "lane" / "runtime"
baseline = root / "baseline" / "runtime"
clang = Path(os.environ.get("CC", "C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"))


def func(source, name):
    start = re.search(r"^(?:static )?[^\n]*\b" + name + r"\([^;]*?\)\s*\{", source, re.M)
    if not start:
        raise ValueError(name)
    return source[start.start():source.index("\n}", start.end()) + 2]


memory = (lane / "vk_memory.c").read_text(encoding="utf-8")
uses = (lane / "vk_texture_uses.h").read_text(encoding="utf-8")
deferred = memory[memory.index("enum { DEAD_IMAGE"):memory.index("// Allocation bytes selected")]
deferred += "static Dead *dead;\n" + "\n".join(func(memory, name) for name in ("destroy_dead", "collect_locked_out"))
batch = uses[uses.index("enum { TEXTURE_USE_BUCKETS"):uses.index("typedef struct TextureUseNode")]
batch += uses[uses.index("typedef struct TextureNativeUse"):uses.index("struct TextureImagePublication")]
batch += uses[uses.index("static struct {\n    TextureMaterialInstance"):uses.index("static unsigned texture_use_image_hash")]
batch += "\n".join(func(uses, name) for name in (
    "texture_use_active", "texture_use_active_remove", "vk_texture_native_use_locked", "texture_native_uses_release",
    "vk_texture_uses_seal", "vk_texture_uses_handed", "vk_texture_uses_abandon", "vk_texture_uses_cancel",
    "texture_use_completed_locked", "vk_texture_uses_complete", "vk_texture_uses_cancel_unsubmitted",
    "vk_texture_uses_shutdown",
))

out = root / "focused"
out.mkdir(exist_ok=True)
source = (root / "native_custody_fixture.c").read_text(encoding="utf-8").replace("/* collector */", deferred)
source = source.replace("/* batch */", batch)
fixture = out / "native_custody_fixture.c"
fixture.write_text(source, encoding="utf-8", newline="\n")
exe = out / "native_custody_check.exe"
env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
subprocess.run([str(clang), "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=undefined", "-fsanitize-trap=undefined",
                "-I" + str(lane), "-I" + str(baseline), str(fixture), "-o", str(exe)], check=True, env=env)
subprocess.run([str(exe)], check=True, env=env)
