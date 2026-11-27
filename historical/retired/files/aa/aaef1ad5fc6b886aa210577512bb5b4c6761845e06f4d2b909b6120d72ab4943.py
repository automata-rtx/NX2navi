from pathlib import Path
import json
import runpy
import subprocess
import sys

work = Path(__file__).resolve().parent
root = work.parents[1]
rt = root / 'runtime'
tests = work / 'syntax'
tests.mkdir(exist_ok=True)

phase = '--phase' in sys.argv
draw = (work / ('phase-draw' if phase else 'edit') / 'runtime/vk_exec_draw.c').read_text()
name = 'static int mfb_phase_guest_writes_known('
if draw.count(name) == 1:
    # The paired producer proof is still staging. Compile against its reviewed implementation.
    patch = (root / 'build/diagnostic-next7-mfb-storage-known-effects/reviewed.patch').read_text()
    known = []
    for line in patch.splitlines():
        if line.startswith('+// The transform'):
            known = [line[1:]]
            continue
        if known and not line.startswith('+'):
            break
        if known:
            known.append(line[1:])
    anchor = 'void *vk_exec_effects_declare(VkExec *ex,'
    assert len(known) > 40 and draw.count(anchor) == 1
    draw = draw.replace(anchor, '\n'.join(known) + '\n' + anchor, 1)
(tests / 'vk_exec_draw.c').write_text(draw)

sys.path.insert(0, str(root / 'tools'))
kit = runpy.run_path(str(root / 'tools/make_game.py'))
msys = Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64')
cc, cxx, env, vma = kit['toolchain'](msys)
hdr = Path('E:/OOT Remake Recomp Project/build/save-thumbnail-test')
cache = Path('F:/Games/2X2Navi/build-cache')
overlay = work / 'syntax-overlay.json'
units = [
    ('vk_exec_draw.c', tests / 'vk_exec_draw.c'),
    ('vk_texture.c', work / 'edit/runtime/vk_texture.c'),
    ('vk.h', work / 'edit/runtime/vk.h'),
]
if phase:
    units.extend((name, work / 'phase-read/runtime' / name) for name in ('vk_exec.c', 'vk_exec.h'))
    units.extend((name, work / 'phase-probe/runtime' / name) for name in (
        'mesh_fb_probe.c', 'meshfb_task_pointer_probe_task_spv.h', 'meshfb_task_pointer_probe_mesh_spv.h'))
overlay.write_text(json.dumps({'version': 0, 'case-sensitive': False, 'roots': [{
    'type': 'directory', 'name': rt.as_posix(), 'contents': [
        {'type': 'file', 'name': name, 'external-contents': source.as_posix()}
        for name, source in units
    ]
}]}))
includes = ['-ivfsoverlay', str(overlay)] + [part
    for p in [rt, hdr, hdr / 'ui', rt / 'third_party/imgui', cache / 'lift', cache / 'gen', vma]
    for part in ['-I', str(p)]]
sources = ('vk_exec_draw.c', 'vk_texture.c', 'vk_exec.c', 'vk_sync.c', 'resource_command_effects.c',
    'mesh_fb_probe.c') if phase else ('vk_exec_draw.c', 'vk_texture.c')
for source in sources:
    cmd = kit['runtime_cmd'](cc, cxx, includes)(rt / source, work / 'throwaway.o')
    at = cmd.index('-o')
    del cmd[at:at + 2]
    cmd[cmd.index('-c')] = '-fsyntax-only'
    subprocess.run(cmd, env=env, check=True, cwd=root)
    print(source, 'syntax PASS')
