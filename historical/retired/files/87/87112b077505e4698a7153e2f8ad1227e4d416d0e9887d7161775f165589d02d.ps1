$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$snapshot = (Resolve-Path "$here/../resource-core-hybrid-player-precision-graph").Path
$source = (Resolve-Path "$here/../../runtime").Path
$manifest = Get-Content "$snapshot/input-manifest.json" -Raw | ConvertFrom-Json
$overlay = Get-Content "$snapshot/overlay.json" -Raw | ConvertFrom-Json
foreach ($file in 'memory.c', 'mem_import_backing.inc') {
    $match = @($overlay.roots | Where-Object name -Like "*/runtime/$file")
    if ($match.Count -ne 1) { throw "Ambiguous pinned source for $file" }
    $match[0].'external-contents' = "$here/lane/runtime/$file" -replace '\\', '/'
}
$fileOverlay = "$here/syntax-overlay.json"
$overlay | ConvertTo-Json -Depth 8 | Set-Content $fileOverlay
$recipe = $manifest.compile.'memory.c'
if (!$recipe) { $recipe = $manifest.compile.'vk_exec_draw.c' }
$clang = $recipe[0]
$env:Path = "$(Split-Path $clang);$env:Path"
$argsList = @('-fsyntax-only', '-ivfsoverlay', $fileOverlay)
for ($i = [Array]::IndexOf($recipe, '-std=gnu11'); $i -lt $recipe.Length; $i++) {
    if ($recipe[$i] -eq '-o') { $i++; continue }
    $argsList += ($recipe[$i] -replace 'vk_exec_draw.c$', 'memory.c')
}
& $clang @argsList
if ($LASTEXITCODE -ne 0) { throw 'Pinned syntax check failed' }

function Source-Slice([string]$text, [string]$start, [string]$end) {
    $from = $text.IndexOf($start)
    if ($from -lt 0) { throw "Missing source start: $start" }
    $until = $text.IndexOf($end, $from)
    if ($until -lt 0) { throw "Missing source end: $end" }
    $text.Substring($from, $until - $from)
}
$memory = (Get-Content "$here/lane/runtime/memory.c" -Raw) -replace "`r`n", "`n"
$backing = Get-Content "$here/lane/runtime/mem_import_backing.inc" -Raw
@(
    Source-Slice $memory "typedef struct {`n    uint64_t address, size, mapping, protection;" "`ntypedef struct {`n    uint64_t lo, hi, mapping, protection;"
    Source-Slice $backing 'enum { BACKING_PROJECT_RECEIPTS' 'int mem_backing_current_range'
) | Set-Content "$here/under-test.inc"
& $clang -std=c11 -O2 -Wall -Wextra -Werror -DRC_BACKING_SINGLE_THREADED -I "$snapshot/inputs/runtime" -I $source "$here/check.c" "$snapshot/inputs/runtime/resource_core_backing.c" -o "$here/check.exe"
if ($LASTEXITCODE -ne 0) { throw 'Receipt fixture build failed' }
& "$here/check.exe"
if ($LASTEXITCODE -ne 0) { throw 'Receipt fixture failed' }
'Pinned syntax, backing lifecycle, permission transitions, capacity and retained read checks passed'
