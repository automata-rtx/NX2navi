from pathlib import Path
p=Path('build/private-buffer-source/tests/indirect_span_capture_check.py')
s=p.read_text()
p.write_text(s.replace('#include "resource_core_registry.c"','#define rc_registry_runtime rc_registry_unused_global\n#include "resource_core_registry.c"\n#undef rc_registry_runtime'))
