$directory = 'build/private-native-mesh-rmw-word'
$toolchain = 'C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin'
$env:PATH = "$toolchain;$env:PATH"
& "$toolchain/clang.exe" -std=c11 -Wall -Wextra -Werror -fsanitize=undefined -fsanitize-trap=undefined -I runtime "$directory/mirror_receipt_check.c" -o "$directory/mirror_receipt_check.exe"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& "$directory/mirror_receipt_check.exe"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
@'
from pathlib import Path
p=Path('build/private-native-mesh-rmw-word')
s=(p/'memory/vk_memory.c').read_text()
start=s.index('typedef struct { PoolRec *r; uint64_t off, size, soff; int chunk; } SnapRange;')
end=s.index('typedef struct { VkBuffer buf; VmaAllocation alloc;',start)
(p/'snapshot_partition_extract.h').write_text(s[start:end])
'@ | & 'C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/python/python.exe' -
if ($LASTEXITCODE) { exit $LASTEXITCODE }
$toolchain = 'C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin'
$env:PATH = "$toolchain;$env:PATH"
& "$toolchain/clang.exe" -std=c11 -Wall -Wextra -Werror -fsanitize=undefined -fsanitize-trap=undefined "$directory/snapshot_partition_check.c" -o "$directory/snapshot_partition_check.exe"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& "$directory/snapshot_partition_check.exe"
