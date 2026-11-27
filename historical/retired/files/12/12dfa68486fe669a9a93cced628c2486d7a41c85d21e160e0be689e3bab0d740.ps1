$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$baseline = (Resolve-Path "$here/../resource-core-hybrid-player-replay-costs").Path
$manifest = Get-Content "$baseline/input-manifest.json" -Raw | ConvertFrom-Json
$overlay = Get-Content "$baseline/overlay.json" -Raw | ConvertFrom-Json
foreach ($file in 'vk_exec_draw.c', 'vk_regular_device_buffer.h', 'vk_regular_device_memory.inc', 'vk_regular_device_draw.inc', 'vk_resolved_buffer_draw.inc') {
    $entry = @($overlay.roots | Where-Object name -Like "*/runtime/$file")
    if ($entry.Count -ne 1) { throw "Ambiguous overlay path for $file" }
    $entry[0].'external-contents' = "$here/lane/runtime/$file" -replace '\\', '/'
}
$fileOverlay = "$here/syntax-overlay.json"
$overlay | ConvertTo-Json -Depth 8 | Set-Content $fileOverlay
foreach ($recipe in $manifest.compile.'vk_exec_draw.c', $manifest.compile.'vk_memory.c') {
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

function Source-Slice([string]$source, [string]$first, [string]$next) {
    $begin = $source.IndexOf($first)
    if ($begin -lt 0) { throw "Fixture start missing: $first" }
    $end = $source.IndexOf($next, $begin)
    if ($end -lt 0) { throw "Fixture end missing: $next" }
    $source.Substring($begin, $end - $begin)
}
$source = "$here/lane/runtime"
$draw = Get-Content "$source/vk_exec_draw.c" -Raw
$memory = Get-Content "$source/vk_regular_device_memory.inc" -Raw
$mesh = Get-Content "$baseline/inputs/runtime/mesh_argument_draw.inc" -Raw
$transfer = Get-Content "$baseline/inputs/runtime/vk_exec_xfer.c" -Raw
if ($transfer -notmatch 'regular_device_prepare_input\(src, n, &s, vk_exec_resource_position\(\), &source_read\) &&\s+source_read\.ordered_result' -or
    $mesh -notmatch 'regular_device_prepare_input\(future->ind,') {
    throw 'A proof-required consumer changed'
}
@(
    Source-Slice $memory 'static int regular_device_select(' 'int vk_regular_inline_uniform_read('
    Get-Content "$baseline/inputs/runtime/vk_regular_device_result.inc" -Raw
    Source-Slice $draw 'static int regular_device_prepare_binding(' '// A buffer descriptor'
    Source-Slice $mesh 'static int mesh_argument_can_prefetch(' 'static int mesh_ahead_take('
) | Set-Content "$here/under-test.inc"
& $clang -std=c11 -O2 -Wall -Wextra -Werror "$here/check.c" -o "$here/check.exe"
if ($LASTEXITCODE -ne 0) { throw 'Draw custody fixture failed to compile' }
& "$here/check.exe"
if ($LASTEXITCODE -ne 0) { throw 'Draw custody fixture failed' }
