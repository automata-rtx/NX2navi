"""Exercise the actual shared registry native-only payload and canonical guard under UBSan."""
from pathlib import Path
import hashlib
import json
import os
import subprocess

focus = Path(__file__).resolve().parent
root = focus.parent
lane = root / 'lane/runtime'
source = focus / 'native_attachment_check.c'
compiler = Path(os.environ.get('CC', 'C:/msys64/ucrt64/bin/clang.exe'))
if not compiler.is_file():
    compiler = Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe')
exe = source.with_suffix('.exe')
env = dict(os.environ, PATH=str(compiler.parent) + os.pathsep + os.environ['PATH'])
subprocess.run([str(compiler), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                '-fsanitize-trap=all', '-DRC_REGISTRY_SINGLE_THREADED', '-I', str(lane), '-I',
                str(root / 'baseline-a6aaf771/runtime'), str(source), str(lane / 'resource_core_registry.c'),
                '-o', str(exe)], env=env, check=True)
subprocess.run([str(exe)], env=env, check=True)
checks = ['uninitialized', 'same-recording-full', 'wrong-recording', 'other-part', 'wrong-birth',
          'same-range-other-image', 'partial-preserves-seed', 'ahead-of-completion', 'raw-opaque-still-blocked',
          'actual-completion', 'late-callback', 'cancel-current', 'invalidate', 'same-image-owner-ABA']
files = [source, lane / 'resource_core_registry.c', lane / 'resource_core_registry.h']
(focus / 'native-attachment-check.json').write_text(json.dumps({'passed': checks, 'source_sha256': {
    src.name: hashlib.sha256(src.read_bytes()).hexdigest() for src in files}}, indent=2) + '\n')
print(f'{len(checks)} attachment registry controls passed')
