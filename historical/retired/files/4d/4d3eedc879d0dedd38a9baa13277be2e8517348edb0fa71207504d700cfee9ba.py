from pathlib import Path
d=Path('build/private-buffer-source')
for name in ('ordered_graphics_feedback_check.py','ordered_sample_restore_check.py'):
    s=(d/'mirror-base'/name).read_text()
    assert s.count('direct_index')==1
    (d/'tests'/name).write_text(s.replace('direct_index','exact_index'))
