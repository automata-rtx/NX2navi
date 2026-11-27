"""Exercise production command-part ownership and completion against modeled queue results."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


def function(source, name):
    start = re.search(r'^\w[^\n]*\b' + name + r'\([^;{}]*\)\s*\{', source, re.MULTILINE)
    if start is None:
        raise ValueError(f'missing production definition: {name}')
    end = start.end()
    nesting = 1
    while nesting:
        nesting += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start.start():end] + '\n'


def main():
    here = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root', type=Path, default=here.parent)
    args = parser.parse_args()
    sync = (args.source_root / 'runtime/vk_sync.c').read_text(encoding='utf-8')
    exec_source = (args.source_root / 'runtime/vk_exec.c').read_text(encoding='utf-8')
    definitions = sync[sync.index('typedef struct {\n    Pending pending;'):sync.index('static void part_owners_submit(')]
    parts = ('pending_push', 'part_owners_finish', 'part_owners_done', 'part_owners_cancel', 'part_primary',
             'vk_completion_add_part_owned', 'part_owners_submit', 'part_owners_handoff', 'part_owners_handed',
             'part_owners_prefix_complete', 'part_owners_close', 'vk_completion_part_reclaim_bytes',
             'vk_completion_add_owned', 'pending_disposable', 'pending_dispose', 'pending_dispose_queue',
             'pending_dispose_remaining', 'part_list', 'progress_marker', 'progress_split')
    # The fixture supplies the queue and platform results, but executes the real part selection, progress wait,
    # callback dispositions and draw-side progress guard. Verify the production queue boundaries as well.
    split = function(sync, 'split_part')
    assert split.index('part_owners_submit(&si)') < split.index('queue_submit(') < split.index('part_owners_handoff(handed)')
    submit = function(sync, 'submit')
    stopped = submit[submit.index('if (recorded == VK_EXEC_RECORD_STOPPED)'):submit.index('    publish_recording_results();')]
    assert 'part_owners_close();' in stopped
    assert submit.index('part_owners_submit(&si)') < submit.rindex('part_owners_close()') < submit.index('queue_submit(')
    assert 'progress_adopt_tail' in function(exec_source, 'vk_exec_graphics_pool_progress')
    shutdown = function(sync, 'vk_sync_shutdown')
    assert shutdown.index('if (uncertain > handed)') < shutdown.index('pending_dispose_remaining(')
    assert shutdown.index('if (idle != VK_SUCCESS)') < shutdown.index('pending_dispose_remaining(completed, handed, 1)')
    cc = os.environ.get('CC') or shutil.which('clang')
    if not cc:
        raise SystemExit('Clang is required (set CC)')
    clang = Path(shutil.which(cc) or cc).resolve()
    env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ.get('PATH', ''))
    with tempfile.TemporaryDirectory(prefix='command-part-ownership-') as directory:
        work = Path(directory)
        traced = 'VK_POOL_FALLBACK_EVENT("queue-prefix-wait"' in sync
        sources = f'#define TEST_PHASE_TRACE {int(traced)}\n' + definitions + '\n'.join(function(sync, name) for name in parts)
        sources += function(exec_source, 'vk_exec_graphics_pool_reclaimable')
        (work / 'command_part_ownership.inc').write_text(sources, encoding='utf-8')
        exe = work / ('check.exe' if os.name == 'nt' else 'check')
        subprocess.run([str(clang), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=undefined', '-fsanitize-trap=undefined', '-I', str(work),
                        str(here / 'command_part_ownership_check.c'), '-o', str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True, timeout=20)


if __name__ == '__main__':
    main()
