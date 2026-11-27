"""Exercise actual named-pool selection and recorder ownership without a GPU."""

import hashlib
import json
import os
from pathlib import Path
import subprocess


HERE = Path(__file__).resolve().parent
OVERLAY = HERE.parent / 'source/runtime'
MATCH = HERE.parents[3]
PINNED_DRAW = MATCH / 'ordered-successor/source/runtime/vk_exec_draw.c'
ARENA = MATCH / 'writer-growth/source/runtime/texture_indirect_arena.inc'
USES = MATCH / 'replay-streamline/source/runtime/vk_texture_uses.h'
CLANG = Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe')


def function(path, signature):
    text = path.read_text(encoding='utf-8')
    start = text.index(signature + '(')
    return text[start:text.index('\n}', start) + 2]


def original_path(path, rename):
    body = function(path, 'static VkDescriptorSet pool_sync_draw')
    stop = body.index('    for (;;) {\n        int index = PL.cur;')
    body = body[:stop] + '    rt_fatal("fixture unexpectedly reached direct bank selection");\n}\n'
    body = body.replace('pool_sync_draw(', rename + '(', 1)
    # This variable is used solely by the discarded direct-bank continuation.
    body = body.replace('    draw->indirect_spare_at = (RcRegistryPosition){0};',
                        '    (void)spare;\n    draw->indirect_spare_at = (RcRegistryPosition){0};')
    return body


def main():
    tracker = OVERLAY / 'texture_table_draw.inc'
    fixture = (HERE / 'pool_integration.c').read_text(encoding='utf-8')
    pieces = [function(USES, f) for f in (
        'static uint64_t texture_sampler_publication_use_locked', 'uint64_t vk_sampler_publication_use',
        'static void texture_sampler_uses_release')]
    pieces.extend(function(ARENA, f) for f in (
        'static void indirect_root_release', 'static int indirect_history_complete',
        'static void indirect_pool_collect_locked', 'static void indirect_bind'))
    pieces.extend(function(tracker, f) for f in (
        'static void named_table_dirty', 'static void named_table_dirty_observed',
        'static void named_table_dirty_frontier', 'static void named_table_open_window',
        'static void named_table_schedule_pending'))
    # Search for the implementation signature, which also occurs as a forward declaration.
    watcher = tracker.read_text(encoding='utf-8')
    at = watcher.index('static void named_table_watch_refresh(RcRegistryPosition position, int groups_safe) {')
    pieces.append(watcher[at:watcher.index('\n}', at) + 2])
    fixture = fixture.replace('/* PRODUCTION_FNS */', '\n\n'.join(pieces))
    fixture = fixture.replace('/* POOL_PATHS */', '\n\n'.join((original_path(PINNED_DRAW, 'baseline_pool_sync'),
        original_path(OVERLAY / PINNED_DRAW.name, 'candidate_pool_sync'))))
    work = HERE / 'headless'
    work.mkdir(exist_ok=True)
    src, exe = work / 'pool_integration.c', work / 'pool-integration.exe'
    src.write_text(fixture, encoding='utf-8', newline='\n')
    env = dict(os.environ, PATH=str(CLANG.parent) + os.pathsep + os.environ['PATH'], TEMP=str(work), TMP=str(work))
    subprocess.run([str(CLANG), '-std=gnu17', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                    '-fsanitize-trap=undefined', '-I', str(OVERLAY), str(src), str(OVERLAY / 'fresh_deps.c'),
                    '-o', str(exe)], env=env, check=True)
    result = subprocess.run([str(exe)], env=env, check=False, text=True, capture_output=True)
    print(result.stdout + result.stderr, end='')
    inputs = [OVERLAY / name for name in ('named_pool_worker_reuse.inc', 'named_pool_worker_reuse_key.h',
        'texture_table_draw.inc', 'fresh_deps.c', 'vk_exec_draw.c')]
    receipt = dict(exit_code=result.returncode, scenarios=result.stdout.splitlines(), failure=result.stderr,
                   production_sha256={p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs})
    (HERE / 'integration-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    return result.returncode


if __name__ == '__main__':
    raise SystemExit(main())
