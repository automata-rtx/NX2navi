"""Round-trip the exact production compatibility failure formatter through the matched-save parser."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[1]
sys.path.insert(0, str(root / "tests"))
from bind_recipe_check import function
from terminal_report import graphics_terminal

runtime = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else root / "runtime"
source = (runtime / "vk_exec.c").read_text(encoding="utf-8")
extract = lambda start, name: function(source[source.index(start):], name)
fixture = r'''
#include "vk_exec.h"
#include "host.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static unsigned recording_failed;
#define RECORDING_RESOURCE_UNAVAILABLE 1

void rt_log(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
}
''' + "\n".join(extract(start, name) for start, name in [
    ("void vk_exec_required_graphics_unavailable(VkExec *ex", "vk_exec_required_graphics_unavailable"),
    ("void vk_exec_graphics_storage_failure_log(const VkExecStorageFailure *s)", "vk_exec_graphics_storage_failure_log"),
    ("static void graphics_preparation_unavailable(VkExec *ex", "graphics_preparation_unavailable"),
    ("void vk_exec_graphics_preparation_unavailable(VkExec *ex", "vk_exec_graphics_preparation_unavailable"),
]) + r'''
int main(int argc, char **argv) {
    assert(argc == 2);
    const int scratch = !strcmp(argv[1], "scratch");
    const int pipeline = !strcmp(argv[1], "pipeline");
    const uint64_t scene = scratch ? 11999 : 13554;
    const uint64_t operation = scratch ? 22644 : 48718;
    prog_t program = {.serial = scratch ? 12 : 61};
    VkExec ex = {.fence = scene, .resource_op = operation, .prog = &program};
    VkExecPreparationFailure failure = {
        .owner = scratch ? VK_EXEC_PREPARATION_SCRATCH : pipeline ?
            VK_EXEC_PREPARATION_PIPELINE : VK_EXEC_PREPARATION_POOL_IMAGE,
        .reason = scratch ? VK_EXEC_PREPARATION_PRESSURE : VK_EXEC_PREPARATION_DESCRIPTOR_SOURCE,
        .result = VK_EXEC_GRAPHICS_INVALIDATED, .detail = 4, .role = 1, .slot = 5,
        .stage = scratch ? "scratch-capacity" : pipeline ? "pipeline-pending" : "pool-ring-pressure",
        .issue = {
            .prepared = {scene, 2 * operation}, .actual = {scene, 2 * operation - scratch * 2},
            .gate = scratch ? "issue-scratch" : pipeline ? "issue-pipeline" : "issue-pool",
            .pipeline = (VkPipeline)(uintptr_t)0xabc, .marker = 42,
            .prior_pipeline = 1, .prior_pool = !pipeline, .has_pool = !pipeline,
            .pool_read = {scene, 2 * operation}, .pool_index = 2, .pool_generation = 10,
            .pool_kinds = 0x4, .required_kinds = 0x8, .scratch_merges = 1,
        },
    };
    vk_exec_graphics_preparation_unavailable(&ex, scratch || pipeline ? 26 : 48,
        VK_EXEC_GRAPHICS_INVALIDATED, &failure, "unavailable");
    assert(recording_failed == RECORDING_RESOURCE_UNAVAILABLE);
}
'''

tool = Path("C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64")
headers = root.parents[1] / "build/save-thumbnail-test"
cache = Path("F:/Games/2X2Navi/build-cache")
env = dict(os.environ, PATH=str(tool / "bin") + os.pathsep + os.environ["PATH"])
markers = {"compatibility_issue": ["required graphics compatibility issue"]}
with tempfile.TemporaryDirectory(prefix="compat-issue-") as tmp:
    source_file = Path(tmp) / "verify.c"
    exe = Path(tmp) / "verify.exe"
    source_file.write_text(fixture, encoding="utf-8")
    subprocess.run([str(tool / "bin/clang.exe"), "-std=gnu11", "-Werror", "-fsanitize=undefined", "-fsanitize-trap=all",
        *["-I" + str(p) for p in (runtime, headers, headers / "ui", runtime / "third_party/imgui",
             cache / "lift", cache / "gen", tool / "include/vma")],
        str(source_file), "-o", str(exe)], env=env, check=True)
    for case, owner, operation in (("pipeline", "pipeline", 48718), ("pool", "pool-image", 48718), ("scratch", "scratch", 22644)):
        log = subprocess.check_output([str(exe), case], env=env, text=True).splitlines()
        prior = log[0].replace("read=", "read=7/8 ignored=", 1)
        result = graphics_terminal([prior] + log, markers)
        assert result["operation"] == operation and result["typed_receipt"]["owner"] == owner
        receipt, = result["failure_receipts"]["compatibility_issue"]
        assert receipt["line"] == 2 and receipt["state"]["gate"] == "issue-" + case
        assert int(receipt["state"]["actual"].split("/")[1]) == 2 * operation - 2 * (case == "scratch")
        assert receipt["state"]["required_kinds"] == "0x8"
        assert graphics_terminal(log[:-1], markers) is None
print("Exact production compatibility formatter: pipeline, pool and scratch joins, shifted actual position and no-terminal control passed.")

