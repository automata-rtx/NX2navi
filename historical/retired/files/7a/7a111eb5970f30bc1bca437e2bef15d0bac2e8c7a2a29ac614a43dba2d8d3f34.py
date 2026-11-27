from difflib import SequenceMatcher
from pathlib import Path

staging=Path('build/private-buffer-source')
paths=('runtime/vk.h','runtime/vk_memory.c','runtime/vk_exec_draw.c',
       'tests/indirect_span_capture_check.py','tests/ordered_graphics_feedback_check.py','tests/ordered_sample_restore_check.py')
pending=[]
for name in paths:
    live=Path(name)
    previous=(staging/'acceptance-base'/live.name).read_bytes()
    assert live.read_bytes()==previous, f'parallel edit in {name}'
    staged=(staging/live).read_text()
    if name=='runtime/vk.h':
        marker='// The caller retains span ownership through finish/cancel and consumes CPU results only after successful finish.\n'
        assert staged.count(marker)==1
        staged=staged.replace(marker,marker+'// The hold protects mapping and GPU producer order. Ordinary CPU store ordering remains with the guest.\n')
    lines=previous.splitlines(keepends=True)
    normalized=[line.rstrip(b'\r\n') for line in lines]
    additions=staged.encode().splitlines()
    out=[]
    for op,a,b,x,y in SequenceMatcher(None,normalized,additions,autojunk=False).get_opcodes():
        if op=='equal':
            out+=lines[a:b]
        elif op!='delete':
            anchor=lines[a] if a<len(lines) else lines[-1]
            end=b'\r\n' if anchor.endswith(b'\r\n') else b'\n'
            out.extend(line+end for line in additions[x:y])
    merged=b''.join(out)
    assert merged.replace(b'\r\n',b'\n')==staged.encode(), f'merge changed source in {name}'
    pending.append((live,previous,merged))

for live,previous,merged in pending:
    assert live.read_bytes()==previous, f'parallel edit in {live}'
    live.write_bytes(merged)
    print(live)
