from pathlib import Path
d = Path('build/private-buffer-source')
c = d/'runtime/vk_memory.c'
s = c.read_text()
marker = 'static uint32_t copy_pool_host_intervals(const PoolRec *pool, uint64_t addr, uint64_t size, RcInterval **out) {'
assert s.count(marker)==1 and 'VkExecHostInputResult vk_exec_host_input_begin' not in s
c.write_text(s.replace(marker,(d/'protected-input.c').read_text(encoding='utf-8-sig')+'\n'+marker))
