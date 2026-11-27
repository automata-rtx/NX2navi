"""Exercise the exact result-store selector against real Windows commit and protection changes."""

from hashlib import sha256
import json
from pathlib import Path
import runpy
import subprocess
from tempfile import TemporaryDirectory


HERE = Path(__file__).resolve().parent
HARNESS = r'''
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FRZ_SHIFT 21
#define FRZ_SIZE (UINT64_C(1) << FRZ_SHIFT)
#define RT_ADDRESS_LIMIT (UINT64_C(4) * FRZ_SIZE)
#define PAGE UINT64_C(4096)
#define ST_FREE 0
#define ST_NORMAL 1
#define ST_INACCESSIBLE 2
#define PERM_RW 3
#define PLAT_MEM_FREE 0
#define PLAT_MEM_RESERVED 1
#define PLAT_PROT_NONE 2
#define PLAT_PROT_READ 3
#define PLAT_PROT_RW 4

typedef struct { uint64_t base, size; unsigned state, perm; } RtMemoryInfo;
static SRWLOCK lock = SRWLOCK_INIT, frz_lock = SRWLOCK_INIT;
#define plat_mutex_lock_shared AcquireSRWLockShared
#define plat_mutex_unlock_shared ReleaseSRWLockShared
#define plat_mutex_trylock TryAcquireSRWLockExclusive
#define plat_mutex_unlock ReleaseSRWLockExclusive
static unsigned char prb[4], frz[4], lzr[4];
static uint64_t mapping = 2, protection = 2, base;
static unsigned queries, permit = PERM_RW;
static uint64_t mem_mapping_region(uint32_t r) { assert(r < 4); return mapping; }
static uint64_t mem_protection_region(uint32_t r) { assert(r < 4); return protection; }
static int mem_mapping_range_unchanged(uint64_t at, uint64_t bytes, uint64_t seen) {
    return seen == mapping && at >= base && at + bytes <= base + 2 * FRZ_SIZE;
}
static void query_locked(uint64_t at, RtMemoryInfo *out) {
    *out = (RtMemoryInfo){base, 2 * FRZ_SIZE, at < base + 2 * FRZ_SIZE ? ST_NORMAL : ST_FREE, permit};
}
'''


CASES = r'''
static int store(uint64_t at, uint64_t seen, uint32_t value) {
    int held = mem_cpu_result_write_hold(at, sizeof value, seen, 1);
    if (held == 1) {
        memcpy((void *)(uintptr_t)at, &value, sizeof value);
        mem_cpu_result_write_unlock_protection(1);
        plat_mutex_unlock_shared(&lock);
    }
    return held;
}

int main(void) {
    base = FRZ_SIZE;
    uint8_t *native = VirtualAlloc((void *)(uintptr_t)base, 2 * FRZ_SIZE, MEM_RESERVE, PAGE_READWRITE);
    if (!native) {
        base += FRZ_SIZE;
        native = VirtualAlloc((void *)(uintptr_t)base, 2 * FRZ_SIZE, MEM_RESERVE, PAGE_READWRITE);
    }
    assert(native && (uintptr_t)native == base);
    uint32_t *words = VirtualAlloc(native + PAGE, 2 * PAGE, MEM_COMMIT, PAGE_READWRITE);
    assert((uintptr_t)words == base + PAGE);
    const unsigned region = base >> FRZ_SHIFT;
    memset(words, 0xd4, 2 * PAGE);
    for (uint32_t i = 0; i < 256; ++i) assert(store(base + PAGE + i * sizeof *words, 2, i) == 1 && words[i] == i);
    assert(queries == 1 && words[256] == UINT32_C(0xd4d4d4d4));

    DWORD old;
    assert(VirtualProtect(words, PAGE, PAGE_READONLY, &old));
    protection += 2;
    frz[region] = 1;
    assert(!store(base + PAGE, 2, 111) && words[0] == 0 && queries == 1);
    frz[region] = 0;
    assert(!store(base + PAGE, 2, 111) && words[0] == 0 && queries == 2);
    assert(VirtualProtect(words, PAGE, PAGE_READWRITE, &old));
    protection += 2;
    assert(store(base + PAGE, 2, 222) == 1 && words[0] == 222 && queries == 3);

    assert(VirtualFree(words, PAGE, MEM_DECOMMIT));
    assert(VirtualAlloc(words, PAGE, MEM_COMMIT, PAGE_READWRITE) == words);
    mapping += 2;
    words[0] = 333;
    assert(store(base + PAGE, 2, 444) == -1 && words[0] == 333 && queries == 3);
    assert(store(base + PAGE, mapping, 555) == 1 && words[0] == 555 && queries == 4);
    permit = 1;
    assert(store(base + PAGE, mapping, 666) == -1 && words[0] == 555 && queries == 4);
    assert(VirtualFree(native, 0, MEM_RELEASE));
    puts("writable host: 256 repeated stores, exact guard, real read-only/remap, stale rejection, 4 actual native queries");
}
'''


def main():
    pin = HERE / 'integrated-inputs/cfe0706dbc83f5c6'
    memory = pin / 'lane/runtime/memory.c'
    proof = json.loads((pin / 'composition.json').read_text())
    assert sha256(memory.read_bytes()).hexdigest() == proof['effective_lane_sha256']['runtime/memory.c']
    source = memory.read_text(encoding='utf8')
    start = source.index('typedef struct {\n    uint64_t lo, hi, mapping, protection;')
    end = source.index('// A lazy fault may wait', start)
    runtime = runpy.run_path(str(HERE / 'build_candidate.py'))
    platform = runtime['BASELINE'] / 'runtime/platform/win32.c'
    native = platform.read_text(encoding='utf8')
    begin = native.index('int plat_mem_state(')
    native = native[begin:native.index('\nint plat_mem_census', begin)]
    native = native.replace('    MEMORY_BASIC_INFORMATION mbi;', '    ++queries;\n    MEMORY_BASIC_INFORMATION mbi;', 1)
    capture = json.loads((runtime['HYBRID'] / 'input-manifest.json').read_text())
    compiler = capture['compile']['vk_texture.c'][0]
    with TemporaryDirectory(prefix='writable-host-', dir=HERE) as directory:
        c = Path(directory) / 'check.c'
        exe = c.with_suffix('.exe')
        c.write_text(HARNESS + native + source[start:end] + CASES, encoding='utf8')
        env = runtime['link_environment'](capture)
        subprocess.run([compiler, '-std=c17', '-Wall', '-Wextra', '-Werror', str(c), '-o', str(exe)],
                       env=env, creationflags=subprocess.CREATE_NO_WINDOW, check=True)
        result = subprocess.run([str(exe)], env=env, text=True, stdout=subprocess.PIPE,
                                creationflags=subprocess.CREATE_NO_WINDOW, check=True)
        receipt = {'source': proof['effective_lane_sha256']['runtime/memory.c'],
                   'native_query_source': sha256(platform.read_bytes()).hexdigest(), 'result': result.stdout.strip()}
    (HERE / 'writable-host.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf8')
    print(receipt['result'])


if __name__ == '__main__':
    main()
