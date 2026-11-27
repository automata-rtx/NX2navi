$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$baseline = (Resolve-Path "$here/../resource-core-hybrid-player-replay-costs").Path
$manifest = Get-Content "$baseline/input-manifest.json" -Raw | ConvertFrom-Json
$overlay = Get-Content "$baseline/overlay.json" -Raw | ConvertFrom-Json
foreach ($file in 'vk_exec_draw.c', 'vk_memory.c', 'vk_native_effects.h', 'resource_command_effects.c') {
    $entry = @($overlay.roots | Where-Object name -Like "*/runtime/$file")
    if ($entry.Count -ne 1) { throw "Ambiguous overlay path for $file" }
    $entry[0].'external-contents' = "$here/lane/runtime/$file" -replace '\\', '/'
}
$fileOverlay = "$here/syntax-overlay.json"
$overlay | ConvertTo-Json -Depth 8 | Set-Content $fileOverlay
$effects = @($manifest.compile.'vk_exec_draw.c')
$effects[$effects.Length - 1] = (Join-Path (Split-Path $effects[-1]) 'resource_command_effects.c')
foreach ($recipe in $manifest.compile.'vk_exec_draw.c', $manifest.compile.'vk_memory.c', $effects) {
    if (!$recipe) { throw 'Pinned compile command missing' }
    $clang = $recipe[0]
    $env:Path = "$(Split-Path $clang);$env:Path"
    $arguments = @('-fsyntax-only', '-ivfsoverlay', $fileOverlay)
    for ($i = [Array]::IndexOf($recipe, '-std=gnu11'); $i -lt $recipe.Length; $i++) {
        if ($recipe[$i] -eq '-o') { $i++; continue }
        $arguments += $recipe[$i]
    }
    & $clang @arguments
    if ($LASTEXITCODE -ne 0) { throw "Clang check failed for $($recipe[-1])" }
    Write-Output "Clang syntax passed for $(Split-Path $recipe[-1] -Leaf)"
}
$draw = Get-Content "$here/lane/runtime/vk_exec_draw.c" -Raw
$from = $draw.IndexOf('static int effect_target_projection(')
if ($from -lt 0) { throw 'Cannot find declaration projection function' }
$until = $draw.IndexOf('static int effect_tensor_outputs(', $from)
if ($until -lt 0) { throw 'Cannot find end of declaration projection function' }
$draw.Substring($from, $until - $from) | Set-Content "$here/projection-under-test.inc"
& $clang -std=c11 -O2 -Wall -Wextra -Werror "$here/check.c" -o "$here/check.exe"
if ($LASTEXITCODE -ne 0) { throw 'Fixture compilation failed' }
& "$here/check.exe"
if ($LASTEXITCODE -ne 0) { throw 'Fixture failed' }
