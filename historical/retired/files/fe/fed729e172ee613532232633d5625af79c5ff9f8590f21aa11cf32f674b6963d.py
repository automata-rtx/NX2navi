"""Exercise the exact shared retention admission with deterministic capacity telemetry."""

import json
import os
from pathlib import Path
from shutil import copyfile
import subprocess
import sys


HERE = Path(__file__).resolve().parent
PARENT = HERE.parent / 'resource-core-hybrid-graphics-pipeline-residency'
LANE = Path(sys.argv[1]).resolve(strict=True) / 'lane/runtime'
OUT = HERE / 'host-check'
OUT.mkdir(exist_ok=True)
for name in ('resource_core_budget.c', 'resource_core_budget.h'):
    copyfile(LANE / name, OUT / name)
name = 'resource_core_admission.h'
path = PARENT / 'inputs/runtime' / name
copyfile(path if path.is_file() else PARENT / 'baseline-f9bd08dd/runtime' / name, OUT / name)

test = OUT / 'retention.c'
test.write_text(r'''
#include <assert.h>
#include <stdio.h>
#define RC_BUDGET_TEST
#include "resource_core_budget.h"

static unsigned lock_depth, calls, samples;
static uint64_t expected;
uint64_t rc_budget_test_now_ns(void) { return 1000000000u; }
void rc_budget_test_lock(void) { assert(!lock_depth); ++lock_depth; }
void rc_budget_test_unlock(void) { assert(lock_depth == 1); --lock_depth; }
void rc_budget_test_sample(RcBudgetSample *out) {
    assert(lock_depth == 1);
    ++samples;
    *out = (RcBudgetSample){0};
}
void rc_budget_test_wait(uint32_t milliseconds) { (void)milliseconds; assert(!lock_depth); }
#include "resource_core_budget.c"

static unsigned retire(void *context, uint64_t surplus) {
    assert(!lock_depth && surplus == expected && context == &calls);
    ++calls;
    RcBudgetProgress nested;
    resource_core_budget_service_retention(9, 1, retire, context, &nested);
    assert(nested.reclaim == RC_BUDGET_RECLAIM_BUSY);
    return calls == 1 ? RC_BUDGET_RECLAIM_PENDING : RC_BUDGET_RECLAIM_DESTROYED;
}

int main(void) {
    resource_core_budget_test_reset();
    RcBudgetProgress result;
    resource_core_budget_service_retention(100, 100, retire, &calls, &result);
    assert(!calls && !result.reclaim);
    expected = 50;
    resource_core_budget_service_retention(150, 100, retire, &calls, &result);
    assert(calls == 1 && result.reclaim == RC_BUDGET_RECLAIM_PENDING && !result.blocked_mask && !samples);
    expected = 25;
    resource_core_budget_service_retention(125, 100, retire, &calls, &result);
    assert(calls == 2 && result.reclaim == RC_BUDGET_RECLAIM_DESTROYED && !result.blocked_mask && samples == 1);
    assert(!lock_depth);
    puts("retention: exact 50/25-byte caps, provider unlocked, concurrent trim deferred, pending granted no sample credit");
}
''', encoding='utf-8')
compiler = json.loads((PARENT / 'input-manifest.json').read_bytes())['compile']['vk_pipeline.c'][0]
env = {**os.environ, 'PATH': str(Path(compiler).parent) + os.pathsep + os.environ.get('PATH', '')}
exe = OUT / 'retention.exe'
subprocess.run([compiler, '-std=gnu11', str(test), '-o', str(exe)], env=env, check=True)
subprocess.run([str(exe)], env=env, check=True)
