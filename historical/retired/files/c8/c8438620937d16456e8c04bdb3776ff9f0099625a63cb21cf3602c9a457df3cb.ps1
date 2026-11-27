@'
import re
from pathlib import Path
p=Path('build/private-native-mesh-rmw-word/integration')
def get(source,name):
    m=re.search(r'^(?:static )?[A-Za-z_][\w \t*]*\b'+name+r'\([^;{}]*\)\s*\{',source,re.M)
    assert m,name
    n=1
    end=m.end()
    while n:
        n+=(source[end]=='{')-(source[end]=='}')
        end+=1
    return source[m.start():end]
(p/'lazy_extract.h').write_text(get((p/'memory.c').read_text(),'mem_lazy_range_unborrowed')+'\n')
source=(p/'vk_memory.c').read_text()
names=('native_rmw_word_release','native_rmw_word_binding_canceled','native_rmw_word_record_physical',
       'vk_mem_native_rmw_word_bind','native_rmw_word_cancel_tickets','vk_mem_native_rmw_word_cancel',
       'native_rmw_word_cancel_submitted','vk_mem_native_rmw_word_issued')
(p/'cancel_extract.h').write_text('\n'.join(get(source,n) for n in names)+'\n')

'@ | & 'C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/python/python.exe' -
if ($LASTEXITCODE) { exit $LASTEXITCODE }
$stage = 'build/private-native-mesh-rmw-word/integration'
$toolchain='C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin'
$env:PATH="$toolchain;$env:PATH"
& "$toolchain/clang.exe" -std=c11 -Wall -Wextra -Werror -fsanitize=undefined -fsanitize-trap=undefined "$stage/lazy_cancel_check.c" -o "$stage/lazy_cancel_check.exe"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& "$stage/lazy_cancel_check.exe"
