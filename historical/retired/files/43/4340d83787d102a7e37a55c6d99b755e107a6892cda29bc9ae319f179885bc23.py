"""Check the production virtual placement, native owner and recording batch on the host."""

import os
from pathlib import Path
import re
import subprocess


root = Path(__file__).resolve().parent
lane = root / "lane" / "runtime"
baseline = root / "baseline-c4e5dff3" / "runtime"
clang = Path(os.environ.get("CC", "C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"))


def func(source, name):
    start = re.search(r"^(?:static )?[^\n]*\b" + name + r"\([^;]*?\)\s*\{", source, re.M)
    if not start:
        raise ValueError(name)
    line_end = source.index("\n", start.end())
    if source[start.end():line_end].rstrip().endswith("}"):
        return source[start.start():line_end]
    return source[start.start():source.index("\n}", start.end()) + 2]


memory = (lane / "vk_memory.c").read_text(encoding="utf-8")
uses = (lane / "vk_texture_uses.h").read_text(encoding="utf-8")
texture = (lane / "vk_texture.c").read_text(encoding="utf-8")
nvn = (baseline / "nvn_api.h").read_text(encoding="utf-8")
frontend = (baseline / "nvn_api_core.c").read_text(encoding="utf-8")
mapping_type_end = nvn.index("} nvn_mapping_t;") + len("} nvn_mapping_t;")
mapping_type = nvn[nvn.rindex("typedef struct {", 0, mapping_type_end):mapping_type_end]
mapping = "\n".join(func(memory, name) for name in (
    "phys_find", "placement_virtual_flags", "placement_physical_flags", "placement_pool_open", "placement_pool_close",
))
mapping += memory[memory.index("typedef struct {\n    PoolRec *physical;\n    uint64_t offset"):memory.index("static VkNativeMappingResult native_mapping_locked")]
mapping += "\n".join(func(memory, name) for name in ("native_mapping_locked", "vk_native_mapping_probe"))
mapping += "\n".join(func(memory, name) for name in ("vk_native_effect_topology", "native_effect_extent", "vk_native_effect_note"))
mapping += '\n#include "vk_native_effect_history.inc"\n'
frontend_setup = frontend[frontend.index("typedef struct {\n    const pool_t *key, *setup;"):frontend.index("// ---------- Device")]
frontend_setup += "\n".join(func(frontend, name) for name in (
    "pool_gpu_visible", "pool_publish", "check_request",
)).replace("pool_index", "guest_pool_index")
for name in ("nvnMemoryPoolInitialize", "nvnMemoryPoolMapVirtual"):
    start = frontend.index(f"NVN_API({name}) {{")
    end = frontend.index("\n}", start) + 2
    frontend_setup += "\n" + frontend[start:end].replace(f"NVN_API({name})", f"static void {name}(Cpu *c)")
bindings = "\n".join(func(texture, name) for name in (
    "native_custody_layout", "native_mapping_layout", "native_texture_mapping_matches", "vk_texture_binding_receipt_locked",
))
deferred = memory[memory.index("enum { DEAD_IMAGE"):memory.index("// Allocation bytes selected")]
deferred += "static Dead *dead;\n" + "\n".join(func(memory, name) for name in ("destroy_dead", "collect_locked_out"))
batch = uses[uses.index("enum { TEXTURE_USE_BUCKETS"):uses.index("typedef struct TextureUseNode")]
batch += uses[uses.index("typedef struct TextureNativeUse"):uses.index("struct TextureImagePublication")]
batch += uses[uses.index("static struct {\n    TextureMaterialInstance"):uses.index("static unsigned texture_use_image_hash")]
batch += "\n".join(func(uses, name) for name in (
    "texture_use_active", "texture_use_active_remove", "texture_native_use", "vk_texture_native_use_locked",
    "vk_texture_native_clear", "texture_native_uses_release",
    "vk_texture_native_content_active_locked", "vk_texture_native_content_select_locked",
    "vk_texture_uses_seal", "vk_texture_uses_handed", "vk_texture_uses_abandon", "vk_texture_uses_cancel",
    "texture_use_completed_locked", "vk_texture_uses_complete", "vk_texture_uses_cancel_unsubmitted",
    "vk_texture_uses_shutdown",
))

out = root / "focused"
out.mkdir(exist_ok=True)
source = (root / "native_content_fixture.c").read_text(encoding="utf-8").replace("/* collector */", deferred)
source = source.replace("/* batch */", batch).replace("/* mapping */", mapping_type + "\n" + mapping)
source = source.replace("/* placement check */", func(texture, "native_placement_independent"))
source = source.replace("/* guest API */", frontend_setup).replace("/* binding check */", bindings)
fixture = out / "native_content_fixture.c"
fixture.write_text(source, encoding="utf-8", newline="\n")
exe = out / "native_content_check.exe"
env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
subprocess.run([str(clang), "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=undefined", "-fsanitize-trap=undefined",
                "-DRC_BACKING_SINGLE_THREADED=1", "-I" + str(lane), "-I" + str(baseline), str(fixture),
                str(baseline / "resource_core_backing.c"), "-o", str(exe)], check=True, env=env)
subprocess.run([str(exe)], check=True, env=env)
