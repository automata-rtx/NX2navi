from pathlib import Path
from difflib import unified_diff
p=Path('tests/resource_core_native_image_check.c')
old=p.read_bytes().decode()
stage=Path('build/private-native-image-relocate')
fixture=(stage/'cases.txt').read_text(encoding='utf-8-sig').rstrip()+'\n\n'
anchor='int main(void) {'
assert old.count(anchor)==1
new=old.replace(anchor,fixture+anchor+'\n    relocate_whole_bound_image();\n    relocate_bound_recording_fate();',1)
diff=''.join(unified_diff(old.splitlines(keepends=True),new.splitlines(keepends=True),'a/'+p.as_posix(),'b/'+p.as_posix()))
(stage/'tests.patch').write_bytes(diff.encode())
private=stage/'edit/tests'
private.mkdir(parents=True,exist_ok=True)
(private/p.name).write_bytes(new.replace('#include "../runtime/resource_core_registry.c"',
 '#include <string.h>\n#include "../runtime/resource_core_registry.c"').encode())
