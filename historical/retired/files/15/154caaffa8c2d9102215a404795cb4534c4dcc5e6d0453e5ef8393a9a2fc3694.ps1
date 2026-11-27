$stage='build/private-native-image-baseline'
$py='C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/python/python.exe'
& $py "$stage/extract.py"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
$base='C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64'
$env:PATH="$base/bin;$env:PATH"
$stage='build/private-native-image-baseline'
& "$base/bin/clang.exe" -std=c11 -O1 -fsanitize=undefined -fsanitize-trap=undefined "-I$base/include/vma" -DRC_REGISTRY_SINGLE_THREADED=1 -DRC_BACKING_SINGLE_THREADED=1 "$stage/baseline_check.c" runtime/resource_core_registry.c runtime/resource_core_backing.c -o "$stage/baseline_check.exe"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& "$stage/baseline_check.exe"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
