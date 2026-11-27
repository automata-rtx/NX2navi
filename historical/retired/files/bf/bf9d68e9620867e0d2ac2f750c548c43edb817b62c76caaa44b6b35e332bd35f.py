"""Exercise the production idle-list transitions with counted, synthetic pipeline handles."""

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


HERE = Path(__file__).resolve().parent
PREFIX = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define PIPE_BUCKETS 8
typedef int PlatMutex;
typedef intptr_t VkDevice;
typedef struct { uint64_t amount[8]; } RcAdmissionVector;
enum { RC_BUDGET_RECLAIM_NONE = 0, RC_BUDGET_RECLAIM_DESTROYED = 2, RC_BUDGET_RECLAIM_BUSY = 4 };
typedef struct Pipe {
    struct Pipe *next, *idle_next, **idle_link;
    uint64_t hash;
    struct { intptr_t pipeline; } info;
    void *bindings;
    int pre, used, building;
} Pipe;
static Pipe *pipes[PIPE_BUCKETS], *idle_compute;
static struct { PlatMutex lock; int ready; VkDevice device; } P = {0, 1, 42};
static PlatMutex idle_compute_reclaim_lock;
static int pipe_budget_stopping;
static int destroyed[20];
static int plat_mutex_trylock(PlatMutex *lock) { if (*lock) return 0; *lock = 1; return 1; }
static void plat_mutex_unlock(PlatMutex *lock) { assert(*lock); *lock = 0; }
static void vkDestroyPipeline(VkDevice device, intptr_t pipe, void *allocator) {
    assert(device == 42 && pipe > 0 && pipe < 20 && !allocator &&
           !P.lock && idle_compute_reclaim_lock && !destroyed[pipe]);
    destroyed[pipe]++;
}
#define rt_fatal(...) abort()
"""

CASES = r"""
static Pipe *publish(unsigned handle, int demanded) {
    Pipe *p = calloc(1, sizeof *p);
    assert(p);
    p->hash = handle % PIPE_BUCKETS;
    p->info.pipeline = handle;
    p->next = pipes[p->hash];
    pipes[p->hash] = p;
    idle_compute_publish(p, demanded);
    return p;
}
int main(void) {
    Pipe *waiting = publish(1, 1);
    Pipe *handed = publish(2, 0);
    for (unsigned i = 3; i <= 12; ++i) publish(i, 0);
    idle_compute_adopt(handed);
    handed->used = 1;
    P.lock = 1;
    assert(idle_compute_reclaim(NULL, NULL) == RC_BUDGET_RECLAIM_BUSY);
    P.lock = 0;
    assert(idle_compute_reclaim(NULL, NULL) == RC_BUDGET_RECLAIM_DESTROYED);
    for (unsigned i = 5; i <= 12; ++i) assert(destroyed[i]);
    assert(!destroyed[1] && !destroyed[2] && !destroyed[3] && !destroyed[4]);
    assert(idle_compute_reclaim(NULL, NULL) == RC_BUDGET_RECLAIM_DESTROYED);
    assert(destroyed[3] && destroyed[4] && !destroyed[1] && !destroyed[2]);
    assert(idle_compute_reclaim(NULL, NULL) == RC_BUDGET_RECLAIM_NONE);
    assert(pipes[waiting->hash] == waiting && pipes[handed->hash] == handed);
    Pipe *shutdown = publish(13, 0);
    pipe_budget_stopping = 1;
    assert(idle_compute_reclaim(NULL, NULL) == RC_BUDGET_RECLAIM_NONE && !destroyed[13]);
    assert(pipes[shutdown->hash] == shutdown);
    free(waiting);
    free(handed);
    free(shutdown);
    puts("dormant=10 destroyed=10 per_callback=8,2 demanded=1 adopted=1 shutdown_pending=1");
}
"""


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('lane', type=Path)
    lane = cli.parse_args().lane.resolve(strict=True)
    if lane.parent != HERE / 'integrated-inputs':
        cli.error('Expected the exact candidate lane')
    runtime = lane / 'lane/runtime/vk_pipeline.c'
    raw = runtime.read_bytes()
    manifest = json.loads((lane / 'composition.json').read_bytes())
    digest = sha256(raw).hexdigest()
    assert digest == manifest['effective_lane_sha256']['runtime/vk_pipeline.c']
    code = raw.decode()
    start = code.index('static void idle_compute_publish(')
    end = code.index('static void idle_compute_register(void *unused) {', start)
    parent = HERE.with_name('resource-core-hybrid-native-storage-origin')
    toolchain = json.loads((parent / 'input-manifest.json').read_bytes())['toolchain']
    compiler, = (Path(name) for name in toolchain if Path(name).name == 'clang.exe')
    assert sha256(compiler.read_bytes()).hexdigest() == toolchain[str(compiler)]
    env = dict(os.environ, PATH=str(compiler.parent) + os.pathsep + os.environ['PATH'])
    with TemporaryDirectory(prefix='idle-owner-', dir=HERE) as tmp:
        tmp = Path(tmp)
        source, binary = tmp / 'check.c', tmp / 'check.exe'
        source.write_text(PREFIX + code[start:end] + CASES, encoding='utf8')
        subprocess.run([str(compiler), '-std=c17', '-Wall', '-Wextra', '-Werror', str(source), '-o', str(binary)],
                       cwd=tmp, env=env, check=True)
        result = subprocess.run([str(binary)], cwd=tmp, env=env, check=True, text=True, capture_output=True)
    print(result.stdout, end='')
    (HERE / 'host-check.json').write_text(json.dumps({'passed': True, 'runtime_sha256': digest,
        'lane': lane.name, 'observed': result.stdout.strip()}, indent=2) + '\n', encoding='utf8')


if __name__ == '__main__':
    main()
