from pathlib import Path
stage=Path('build/private-gpa-definite')
p=stage/'stage_registry.py'
s=p.read_text()
key='''        !completion->written_count || completion->uncertain_count) return RC_REGISTRY_INVALID;
    for (uint32_t i = 0; i < count; ++i) {'''
new='''        !completion->written_count || completion->written_count > 128 ||
        completion->uncertain_count) return RC_REGISTRY_INVALID;
    for (uint32_t i = 0; i < completion->written_count; ++i) {
        if (!rc_range_valid(completion->written[i])) return RC_REGISTRY_INVALID;
        for (uint32_t j = 0; j < i; ++j)
            if (rc_range_overlap(completion->written[j], completion->written[i])) return RC_REGISTRY_INVALID;
    }
    for (uint32_t i = 0; i < count; ++i) {'''
assert s.count(key)==1
p.write_text(s.replace(key,new))
p=stage/'edit/tests/resource_core_buffer_producer_check.c'
s=p.read_bytes()
assert s.count(b'RC_REGISTRY_STALE && !count'); s=s.replace(b'RC_REGISTRY_STALE && !count',b'RC_REGISTRY_BLOCKED && !count')
p.write_bytes(s)
from difflib import unified_diff
name='tests/resource_core_buffer_producer_check.c'
before=Path(name).read_bytes().decode()
(after:=s.decode())
(stage/'registry-test.patch').write_bytes(''.join(unified_diff(before.splitlines(True),after.splitlines(True),'a/'+name,'b/'+name)).encode())
