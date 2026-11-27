from pathlib import Path
p = Path('runtime/vk.h')
s = p.read_bytes()
marker = b'// Texture lock held. Bind and retain the exact physical pool provider selected by the span.'
add = Path('build/private-buffer-source/runtime/vk.h').read_bytes().split(b'typedef enum {\r\n    VK_EXEC_HOST_INPUT_READY,',1)[1].split(marker,1)[0]
add = b'typedef enum {\r\n    VK_EXEC_HOST_INPUT_READY,' + add
assert s.count(marker)==1 and b'VkExecHostInputRead' not in s
p.write_bytes(s.replace(marker,add+marker))
