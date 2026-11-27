$ErrorActionPreference = 'Stop'
$stage = Split-Path -Parent $PSScriptRoot
$match = Split-Path -Parent $stage
$project = Split-Path -Parent (Split-Path -Parent $match)
$manifest = Join-Path $project '.worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json'
$compiler = (Get-Content $manifest -Raw | ConvertFrom-Json).compile.'vk_exec.c'[0]
$env:Path = "$(Split-Path -Parent $compiler);$env:Path"
$base = Join-Path $match 'replay-suite/source/runtime'
$inherited = Join-Path $match 'writer-growth/source/runtime'
$candidate = Join-Path $stage 'source/runtime/fresh_deps.c'
$defines = [regex]::Matches((Get-Content "$base/fresh_deps.h" -Raw), '\bfresh_deps_\w+(?=\()') |
    ForEach-Object { "-D$($_.Value)=linear_$($_.Value)" }
$flags = @('-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined', '-fsanitize-trap=all', '-I', $base)

& $compiler @flags @defines -c "$base/fresh_deps.c" -o "$PSScriptRoot/linear-fresh-deps.o"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& $compiler @flags "$PSScriptRoot/address-index-check.c" "$PSScriptRoot/linear-fresh-deps.o" -o "$PSScriptRoot/address-index-check.exe"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& "$PSScriptRoot/address-index-check.exe"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& $compiler @flags -I $inherited "$match/replay-suite/tests/texture-rechecks.c" $candidate -o "$PSScriptRoot/texture-rechecks.exe"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& "$PSScriptRoot/texture-rechecks.exe"
exit $LASTEXITCODE
