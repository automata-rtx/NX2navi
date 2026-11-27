$directory = 'build/private-native-mesh-rmw-word'
$toolchain = 'C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin'
$modules = 'D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/diagnostic-next7-foundation-full-observer/diagnostic-runs/field-sync-stock-visuals/terminal-mesh-shaders'
$env:PATH = "$toolchain;$env:PATH"
& "$toolchain/clang.exe" -std=c11 -Wall -Wextra -Werror -fsanitize=undefined -fsanitize-trap=undefined -I runtime "$directory/word_check.c" "$directory/rc_native_rmw_word.c" runtime/resource_core_inventory.c -o "$directory/word_check.exe"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& "$directory/word_check.exe" "$modules/mesh.spv" "$modules/task.spv" "$modules/fs.spv"
