"""Check the exact normal texture pressure request without launching a renderer."""

from argparse import ArgumentParser
import json
import os
from pathlib import Path
import subprocess


HERE = Path(__file__).resolve().parent


def main():
    cli = ArgumentParser(description=__doc__)
    cli.add_argument('lane', type=Path)
    args = cli.parse_args()
    source = (args.lane / 'lane/runtime/vk_texture.c').read_text(encoding='utf-8')
    start = source.index('static uint64_t texture_pressure_peak(')
    stop = source.index('// ---------------------------------------------------------------- per-frame texture work', start)
    prefix = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

enum { RC_BUDGET_COMMIT = 1, RC_BUDGET_GPU_FIRST = 3, RC_BUDGET_GPU_HEAPS = 4,
       RC_ADMISSION_MAX_DOMAINS = RC_BUDGET_GPU_FIRST+RC_BUDGET_GPU_HEAPS,
       VK_MEMORY_HEAP_DEVICE_LOCAL_BIT = 1 };
typedef struct { uint64_t amount[RC_ADMISSION_MAX_DOMAINS]; } RcAdmissionVector;
typedef struct { RcAdmissionVector free, total; unsigned known_mask; } Sample;
typedef struct { Sample sample; RcAdmissionVector available; } RcBudgetSnapshot;
typedef struct { unsigned reclaim, blocked_mask; } RcBudgetProgress;
typedef struct { struct { unsigned memoryHeapCount; struct { unsigned flags; } memoryHeaps[4]; } mem_props; } VkCtx;
typedef struct { uint64_t over, commit, used, budget; } TexturePressure;
static _Thread_local const TexturePressure *texture_pressure_cut;
static VkCtx ctx;
static RcBudgetSnapshot observation;
static RcAdmissionVector submitted;
static unsigned calls;
static VkCtx *vk_ctx(void) { return &ctx; }
static void resource_core_budget_snapshot(RcBudgetSnapshot *out) { *out = observation; }
static int rt_knob(const char *k, const char *fallback) { (void)k; (void)fallback; return 0; }
static void rt_log(const char *f, ...) { (void)f; }
static void resource_core_budget_service(int required, const RcAdmissionVector *wanted, RcBudgetProgress *progress) {
    assert(required && texture_pressure_cut);
    submitted = *wanted;
    ++calls;
    *progress = (RcBudgetProgress){0};
}
'''
    suffix = r'''
int main(void) {
    enum { GPU0 = RC_BUDGET_GPU_FIRST, GPU1, UNKNOWN };
    ctx.mem_props.memoryHeapCount = 3;
    for (int i = 0; i < 3; ++i) ctx.mem_props.memoryHeaps[i].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    observation.sample.known_mask = (1u << RC_BUDGET_COMMIT) | (1u << GPU0) | (1u << GPU1);
    observation.sample.total.amount[GPU0] = observation.sample.total.amount[GPU1] = 1000;
    observation.sample.free.amount[GPU0] = 300;
    observation.sample.free.amount[GPU1] = 200;
    observation.available.amount[RC_BUDGET_COMMIT] = 99;
    observation.available.amount[GPU1] = 55;
    texture_pressure_service(&(TexturePressure){100, 5, 0, 0});
    assert(calls == 1 && !texture_pressure_cut && submitted.amount[RC_BUDGET_COMMIT] == 104);
    assert(submitted.amount[GPU0] == 0 && submitted.amount[GPU1] == 155 && submitted.amount[UNKNOWN] == 0);
    texture_pressure_service(&(TexturePressure){0});
    assert(calls == 1);
    observation.sample.known_mask = 0;
    texture_pressure_service(&(TexturePressure){100, 5, 0, 0});
    assert(calls == 1);
    assert(texture_pressure_peak(UINT64_MAX-2, 9) == UINT64_MAX);
    puts("texture pressure: selected one known local heap and system commit; skipped zero and unknown; disjoint heaps preserved");
}
'''
    check = HERE / 'host-check.c'
    check.write_text(prefix + source[start:stop] + suffix, encoding='utf-8')
    compiler = json.loads((HERE / 'input-manifest.json').read_bytes())['compile']['vk_texture.c'][0]
    env = {**os.environ, 'PATH': str(Path(compiler).parent) + os.pathsep + os.environ.get('PATH', '')}
    exe = HERE / 'host-check.exe'
    subprocess.run([compiler, '-std=gnu11', '-Wall', '-Wextra', '-Werror', str(check), '-o', str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)


if __name__ == '__main__':
    main()
