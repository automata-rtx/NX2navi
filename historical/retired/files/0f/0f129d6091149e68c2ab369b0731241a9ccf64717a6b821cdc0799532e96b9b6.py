import re
from pathlib import Path
stage=Path('build/private-native-image-baseline')
m=(stage/'vk_memory.c').read_text(encoding='utf-8')
def fn(name):
    x=re.search(r'^(?:static )?[A-Za-z_][\w \t*]*\b'+name+r'\([^;{}]*\)\s*\{',m,re.M)
    assert x,name
    left=1
    end=x.end()
    while left:
        left+=(m[end]=='{')-(m[end]=='}')
        end+=1
    return m[x.start():end]
start=m.index('#define IMAGE_ALIAS_BASELINE_LIMIT ')
end=m.index('int vk_mem_bind_image_alias(',start)
(stage/'origin_extract.h').write_text(fn('physical_origin_initialize')+'\n'+fn('pool_device_span')+'\n'+m[start:end],encoding='utf-8')

start=m.index('int vk_mem_bind_image_alias(')
end=m.index('int vk_mem_image_alias_overlaps(',start)
(stage/'origin_bind_extract.h').write_text(m[start:end],encoding='utf-8')
