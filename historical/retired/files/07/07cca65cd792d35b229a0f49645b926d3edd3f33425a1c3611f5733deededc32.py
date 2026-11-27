from pathlib import Path
p=Path('build/private-buffer-source/tests/indirect_span_capture_check.py')
s=p.read_text()
a='#define mo_grow grow'
b='''static void *mo_grow(void *p,int *capacity,int count,size_t size) {
    return count<=*capacity?p:grow(p,capacity,size);
}'''
assert s.count(a)==1
p.write_text(s.replace(a,b))
