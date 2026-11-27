from pathlib import Path
import subprocess, sys
root=Path.cwd()
home=root/'build/private-motion-present'
edit=home/'edit/runtime'
target=home/'red'
target.mkdir(exist_ok=True)
fixture=home/'edit/tests/motion_present_allocation_check.py'
live_test=root/'tests'/fixture.name
run="""import pathlib,sys
p=pathlib.Path(sys.argv.pop(1))
name=sys.argv.pop(1)
sys.argv[0]=name
exec(compile(p.read_bytes(),name,'exec'),{'__name__':'__main__','__file__':name})"""
(target/'vk_device.c').write_bytes((edit/'vk_device.c').read_bytes())
for mode in ('present', 'motion'):
    a=(edit/'gfx_present.c').read_text()
    b=(edit/'vk_dlaa.c').read_text()
    if mode == 'present':
        # Recreate the former behavior of discarding the old image before admission.
        assert a.count('struct PresentSlot replacement = {0};')==1
        a=a.replace('struct PresentSlot replacement = {0};','present_slot_drop(p);\n    struct PresentSlot replacement = {0};')
    else:
        # Recreate missing partial motion rollback.
        assert b.count('    mv_discard(c); // No command')==1
        b=b.replace('    mv_discard(c); // No command can use a motion provider before mv_ok becomes ready.','')
    (target/'gfx_present.c').write_text(a)
    (target/'vk_dlaa.c').write_text(b)
    p=subprocess.run([sys.executable,'-c',run,str(fixture),str(live_test),str(target)],capture_output=True,text=True)
    print(mode, p.stderr.splitlines()[0] if p.stderr else p.stdout, 'exit',p.returncode)
    assert p.returncode and 'Assertion failed:' in p.stderr, p.stderr