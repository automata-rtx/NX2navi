from pathlib import Path
d=Path('build/private-buffer-source')
live=Path('runtime/vk_memory.c')
s=live.read_bytes()
marker=b'static uint32_t copy_pool_host_intervals(const PoolRec *pool, uint64_t addr, uint64_t size, RcInterval **out) {'
assert s.count(marker)==1 and b'VkExecHostInputResult vk_exec_host_input_begin' not in s
newline=b'\r\n' if b'\r\n' in s else b'\n'
new=(d/'protected-input.c').read_text(encoding='utf-8-sig').replace('\n',newline.decode()).encode()+newline
live.write_bytes(s.replace(marker,new+marker))
f=Path('tests/indirect_span_capture_check.py')
old=f.read_text()
assert 'VkExecHostInputRead' not in old and 'mem_mapping_range_unchanged' in old
f.write_bytes((d/f).read_bytes())
