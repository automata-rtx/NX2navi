"""Required pipeline admission survives capacity pressure and remains cancelable."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / "runtime/vk_pipeline.c").read_text(encoding="utf-8")
match = re.search(r"static int pipe_budget_acquire\([^;]*?\) \{", source)
assert match
end, depth = match.end(), 1
while depth:
    depth += (source[end] == "{") - (source[end] == "}")
    end += 1
body = source[match.start():end]
fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include "resource_core_budget.h"
static volatile int32_t pipe_budget_stopping;
static int attempts, services, waits, succeed_at, stop_at;
static uint64_t clock_ns;
static uint64_t plat_now_ns(void) { return clock_ns; }
static void rt_fatal(const char *text, ...) { (void)text; abort(); }
static void rt_log(const char *text, ...) { (void)text; }
static RcAdmissionVector pipe_budget_cost(double mb) {
    RcAdmissionVector v = {{0}};
    v.amount[RC_BUDGET_RAM] = v.amount[RC_BUDGET_COMMIT] = (uint64_t)(mb * 1048576.0);
    return v;
}
RcAdmissionStatus resource_core_budget_reserve(RcBudgetProducer p, int required,
                                               const RcAdmissionVector *cost, RcBudgetTicket *out) {
    assert(p == RC_BUDGET_PIPELINE && required && cost->amount[RC_BUDGET_RAM] == 64 * 1048576);
    (void)out;
    return ++attempts == succeed_at ? RC_ADMISSION_OK : RC_ADMISSION_REFUSED;
}
void resource_core_budget_service(int required, const RcAdmissionVector *cost, RcBudgetProgress *out) {
    assert(required && cost->amount[RC_BUDGET_COMMIT]);
    *out = (RcBudgetProgress){.event = (uint64_t)++services};
}
void resource_core_budget_wait_since(uint64_t event, uint32_t ms) {
    assert(event == (uint64_t)services && ms == 100);
    waits++;
    clock_ns += 31000000000ull; // Pressure duration never means successful work or a fatal timeout.
    if (waits == stop_at) pipe_budget_stopping = 1;
}
'''
fixture += body + r'''
int main(void) {
    RcBudgetTicket ticket = {0};
    succeed_at = 5;
    assert(pipe_budget_acquire(64, &ticket) == 1);
    assert(attempts == 5 && services == 2 && waits == 2);
    attempts = services = waits = 0;
    succeed_at = 0; stop_at = 2;
    assert(pipe_budget_acquire(64, &ticket) == -1);
    assert(attempts == 4 && waits == 2);
}
'''
cc = Path(os.environ["CC"])
env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
work = ROOT / "build/test"
work.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix="pipeline-progress-", dir=work) as directory:
    c = Path(directory) / "check.c"
    exe = Path(directory) / "check.exe"
    c.write_text(fixture, encoding="utf-8")
    subprocess.run([str(cc), "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-fsanitize-trap=all", "-I" + str(ROOT / "runtime"),
                    str(c), "-o", str(exe)], check=True, env=env)
    subprocess.run([str(exe)], check=True, env=env)
print("Required pipeline capacity progress and cancellation passed")
