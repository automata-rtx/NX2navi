"""Run the production packet guards and recipe builder with controlled Vulkan dependencies."""
import json
import os
from pathlib import Path
import subprocess

tests = Path(__file__).resolve().parent
suite = tests.parent
src = suite / "source/runtime"
base = suite.with_name("writer-growth") / "source/runtime"
manifest = suite.parents[2] / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"
command = json.loads(manifest.read_bytes())["compile"]["vk_exec_draw.c"]
cc = Path(command[0])
env = {**os.environ, "PATH": str(cc.parent) + os.pathsep + os.environ["PATH"]}
draw = (src / "vk_exec_draw.c").read_text()
prepared = (src / "vk_bind_prepared.h").read_text()


def between(text, start, end):
    first = text.index(start)
    return text[first:text.index(end, first)]


(tests / "draw-packet-types.inc").write_text(
    between(draw, "typedef struct { uint32_t bytes, reserved; VkDescSlot", "\n") + "\n" +
    between(draw, "typedef struct {\n    VkPipelineLayout layout;", "\ntypedef struct {") + "\n" +
    between(draw, "typedef struct { int cls, use; uint64_t bytes;", "\n") + "\n" +
    between(draw, "typedef struct { int cls, use, has; uint64_t", "\n") + "\n" +
    between(draw, "typedef struct {\n    uint64_t h, tok, authority;", "#define PREP_RESIDENCY_COUNTERS")
)
(tests / "draw-packet-functions.inc").write_text(
    between(prepared, "static uint32_t prepared_bucket", "static PreparedBindings *prepared_hot") +
    between(prepared, "static int prepared_same_epoch", "// Remove hot watches") +
    between(prepared, "static const p_bind_buf *prepared_buffer", "static void prepared_buffer_begin") +
    between(prepared, "static void prepared_changed", "static void prepared_support") +
    between(prepared, "enum { PREP_LIVE", "static PreparedStamp prepared_stamp") +
    between(prepared, "static int prepared_group_valid(VkExec *ex", "// The group's live proof") +
    between(prepared, "enum { PREP_TEXTURE_CERTIFICATE", "static void prepared_texels") +
    between(prepared, "static int prepared_resolve_read_only", "static void prepared_resolve(VkExec")
)
exe = tests / "draw-packets.exe"
includes = []
for i, arg in enumerate(command[:-1]):
    if arg in ("-I", "-isystem"):
        includes += [arg, command[i + 1]]
    elif arg.startswith(("-I", "-D")):
        includes.append(arg)
subprocess.run([str(cc), "-std=gnu11", "-O2", "-fsanitize=undefined", "-fsanitize-trap=all",
                "-I", str(src), "-I", str(base), *includes,
                str(tests / "draw-packets.c"), str(src / "vk_bind_recipe.c"), "-o", str(exe)], env=env, check=True)
subprocess.run([str(exe)], env=env, check=True)
