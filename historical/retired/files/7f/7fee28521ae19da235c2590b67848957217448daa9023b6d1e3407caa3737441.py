"""Exercise production completion-owner disposal without a Vulkan device or game files."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / "runtime/vk_sync.c").read_text()


def function(name):
    match = re.search(r"^(?:static )?(?:void|int) " + name + r"\([^;]*?\) \{", source, re.M)
    assert match, name
    end, depth = match.end(), 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { uint64_t fence; void (*fn)(void *); void *arg; void (*cancel)(void *, int); } Pending;
static int st_lock, res_lock, cv_work;
static uint64_t done;
static Pending *queue, *rqueue;
static int qhead, qn, qcap, rqhead, rqn, rqcap;
static void plat_mutex_lock(int *p) { assert(!*p); *p = 1; }
static void plat_mutex_unlock(int *p) { assert(*p); *p = 0; }
static void plat_cond_broadcast(int *p) { (void)p; assert(st_lock); }
static void rt_fatal(const char *s) { (void)s; abort(); }
'''
for name in ("pending_push", "vk_completion_add_owned", "vk_completion_add", "pending_disposable",
             "pending_dispose", "pending_dispose_queue", "pending_dispose_remaining"):
    fixture += function(name) + "\n"
fixture += r'''
typedef struct { int completed, canceled, may, enqueue; } Owner;
static Owner nested;
static void complete(void *p) { assert(!st_lock); ((Owner *)p)->completed++; }
static void cancel(void *p, int may) {
    assert(!st_lock); Owner *owner = p;
    owner->canceled++; owner->may = may;
    if (owner->enqueue) vk_completion_add_owned(99, complete, cancel, &nested);
}
int main(void) {
    Owner finished = {0}, handed = {0}, never = {.enqueue = 1};
    vk_completion_add_owned(1, complete, cancel, &finished);
    vk_completion_add_owned(2, complete, cancel, &handed);
    vk_completion_add_owned(3, complete, cancel, &never);
    // An undrained device loss releases only never-handed owners, including a callback that adds another owner.
    pending_dispose_remaining(1, 2, 0);
    assert(finished.completed == 1 && !finished.canceled);
    assert(!handed.completed && !handed.canceled && qn == 1);
    assert(never.canceled == 1 && !never.may && !never.completed);
    assert(nested.canceled == 1 && !nested.may);
    pending_dispose_remaining(1, 2, 0);
    assert(qn == 1 && !handed.canceled);
    // A real idle proof releases possible GPU users without claiming successful command execution.
    pending_dispose_remaining(1, 2, 1);
    assert(handed.canceled == 1 && handed.may && !handed.completed && !qn);
    pending_dispose_remaining(1, 2, 1);
    assert(handed.canceled == 1 && finished.completed == 1);
    Owner a = {0}, b = {0}, legacy = {0}, result = {0};
    vk_completion_add_owned(4, complete, cancel, &a);
    vk_completion_add_owned(5, complete, cancel, &b);
    vk_completion_add(6, complete, &legacy);
    pending_push(&rqueue, &rqhead, &rqn, &rqcap, (Pending){4, complete, &result, cancel});
    pending_dispose_remaining(5, 5, 1);
    assert(a.completed == 1 && b.completed == 1 && result.completed == 1);
    assert(!a.canceled && !b.canceled && !legacy.completed && !qn && !rqn);
    assert(!st_lock && !res_lock);
    free(queue); free(rqueue);
    puts("resource core completion ownership: passed");
    return 0;
}
'''

cc = Path(os.environ.get("CC", r"C:\Users\Andrew\AppData\Local\Programs\2NX2Navi\toolchain\msys64\ucrt64\bin\clang.exe"))
work = (ROOT / "build/test").resolve()
work.relative_to(ROOT.resolve())
work.mkdir(parents=True, exist_ok=True)
env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
with tempfile.TemporaryDirectory(prefix="completion-owner-", dir=work) as directory:
    path = Path(directory)
    test = path / "completion.c"
    test.write_text(fixture)
    exe = path / "completion.exe"
    subprocess.run([str(cc), "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-fsanitize-trap=all", str(test), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
