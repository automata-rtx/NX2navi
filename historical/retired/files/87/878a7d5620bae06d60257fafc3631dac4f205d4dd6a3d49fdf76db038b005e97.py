"""Exercise actual renderer failure formatting and matched-save receipt correlation."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

root = Path.cwd()
private = root / "build/private-required-image-failure-report"
sys.path[:0] = [str(root / "tests"), str(root / "build/next-joint-depth-transfer-and-load")]
from bind_recipe_check import function
from terminal_report import graphics_terminal

source = (private / "edited/runtime/vk_exec.c").read_text(encoding="utf-8")
logger = function(source[source.index("static void graphics_preparation_unavailable(VkExec *ex"):],
                  "graphics_preparation_unavailable")
failure = function(source[source.index("void vk_exec_required_graphics_unavailable(VkExec *ex"):], "vk_exec_required_graphics_unavailable")
fixture = r'''
#include "vk_exec.h"
#include "host.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static unsigned recording_failed;
#define RECORDING_RESOURCE_UNAVAILABLE 1

void rt_log(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    putchar('\n');
}
''' + failure + logger + r'''
int main(int argc, char **argv) {
    assert(argc == 2);
    VkExec ex = {.fence = 31, .resource_op = 12};
    VkExecPreparationFailure failure = {.owner = VK_EXEC_PREPARATION_IMAGE,
        .reason = VK_EXEC_PREPARATION_ORDER, .result = VK_EXEC_GRAPHICS_UNAVAILABLE,
        .role = 1, .slot = 1701, .detail = VK_TEXTURE_SAMPLE_CANONICAL_REFUSED,
        .sampled_source = {.stage = "binding-permission", .recorded = 1, .position = {31,24},
            .result = RC_REGISTRY_BLOCKED, .registration = 73, .material = 991,
            .address = 0x4000, .bytes = 0x100, .uploaded = 1},
        .sample = {.position = {31,24}, .member = 5, .status = VK_TEXTURE_SAMPLE_CANONICAL_REFUSED,
            .present = 1}};
    if (!strcmp(argv[1], "load")) {
        ex.fence = 90; ex.resource_op = 77;
        failure = (VkExecPreparationFailure){.owner = VK_EXEC_PREPARATION_IMAGE,
            .reason = VK_EXEC_PREPARATION_ATTACHMENT, .result = VK_EXEC_GRAPHICS_UNAVAILABLE,
            .stage = "attachment-load-capture", .slot = 8, .registration = 829,
            .load = {.position = {90,154}, .present = 1, .guest_format = 52,
                .address = 0x8000, .bytes = 0x510000, .width = 1720, .height = 720, .samples = 1}};
    } else if (!strcmp(argv[1], "success")) {
        rt_log("vk: a normal scene with rendering");
        return 0;
    }
    graphics_preparation_unavailable(&ex, 26, VK_EXEC_GRAPHICS_UNAVAILABLE, &failure, "unavailable");
    assert(recording_failed == RECORDING_RESOURCE_UNAVAILABLE);
}
'''

tool = Path("C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64")
headers = Path("E:/OOT Remake Recomp Project/build/save-thumbnail-test")
cache = Path("F:/Games/2X2Navi/build-cache")
runtime = root / "runtime"
env = dict(os.environ, PATH=str(tool / "bin") + os.pathsep + os.environ["PATH"])
with tempfile.TemporaryDirectory(prefix="required-image-report-") as tmp:
    directory = Path(tmp)
    c = directory / "test.c"
    exe = directory / "test.exe"
    c.write_text(fixture, encoding="utf-8")
    subprocess.run([str(tool / "bin/clang.exe"), "-std=gnu11", "-Werror",
        "-fsanitize=undefined", "-fsanitize-trap=all", "-ivfsoverlay", str(private / "overlay.json"),
        *["-I" + str(p) for p in (runtime, headers, headers / "ui", runtime / "third_party/imgui",
            cache / "lift", cache / "gen", tool / "include/vma")], str(c), "-o", str(exe)], env=env, check=True)
    def logs(case):
        return subprocess.check_output([str(exe), case], env=env, text=True).splitlines()
    sample, load = logs("sampled"), logs("load")
    first = graphics_terminal(load[:-1] + sample)
    second = graphics_terminal(sample[:-1] + load)
    assert first["submission"] == 31 and first["operation"] == 12 and not first["attachment_load"]
    assert first["sampled_source"]["logical"] == "1701" and first["sampled_source"]["registration"] == "73"
    assert first["sampled_source"]["selection"] == "binding-permission"
    assert first["sampled_source"]["cause_read"] == "31/24" and first["sampled_source"]["member"] == "5"
    assert second["submission"] == 90 and second["operation"] == 77 and not second["sampled_source"]
    assert second["attachment_load"]["read"] == "90/154" and second["attachment_load"]["slot"] == "8"
    assert second["attachment_load"]["native_checked"] == "0" and second["attachment_load"]["preserve"] == "-1"
    assert second["image_selection"]["registration"] == "829"
    assert graphics_terminal(sample[:-1] + load[:-1] + logs("success")) is None
    print("Actual terminal formatter and matcher: sampled authority, LOAD geometry, mismatched prior facts, success")

