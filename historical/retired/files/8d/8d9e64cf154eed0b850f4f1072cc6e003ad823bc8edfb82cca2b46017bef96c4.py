from pathlib import Path
import subprocess,re
test=Path('tests/resource_texture_proof_check.py').resolve()
adapter=test.read_text()
head='source = (ROOT / "runtime/vk_texture.c").read_text()'
cut='    if (e->source_canonical) return source_binding_mapped_current(e, position, needs_version, &key);\n'
assert adapter.count(head)==1
script=adapter.replace(head,head+f"\nsource = source.replace({cut!r}, '')")
try:
    exec(compile(script,str(test),'exec'), {'__name__':'__main__','__file__':str(test)})
except subprocess.CalledProcessError as e:
    assert e.returncode==3221226505, e
    print('Baseline refusal reproduced by the exact scoped-race regression.')
else:
    raise SystemExit("Old branch unexpectedly passed")
