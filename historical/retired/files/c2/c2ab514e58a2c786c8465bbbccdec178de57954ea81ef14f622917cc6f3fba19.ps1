$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$baseline = (Resolve-Path "$here/../resource-core-hybrid-player-replay-costs").Path
$field = (Resolve-Path "$here/../resource-core-hybrid-field-replay").Path
$manifest = Get-Content "$baseline/input-manifest.json" -Raw | ConvertFrom-Json
$legacy = Get-Content "$field/input-manifest.json" -Raw | ConvertFrom-Json
$overlay = Get-Content "$baseline/overlay.json" -Raw | ConvertFrom-Json
foreach ($file in 'vk_exec.c', 'vk_exec.h', 'vk_exec_draw.c') {
    $entry = @($overlay.roots | Where-Object name -Like "*/runtime/$file")
    if ($entry.Count -ne 1) { throw "Ambiguous overlay path for $file" }
    $entry[0].'external-contents' = "$here/lane/runtime/$file" -replace '\\', '/'
}
$syntaxOverlay = "$here/syntax-overlay.json"
$overlay | ConvertTo-Json -Depth 8 | Set-Content $syntaxOverlay

foreach ($recipe in $legacy.compile.'vk_exec.c', $manifest.compile.'vk_exec_draw.c') {
    if (!$recipe) { throw 'Pinned compile command missing' }
    $clang = $recipe[0]
    $env:Path = "$(Split-Path $clang);$env:Path"
    $arguments = @('-fsyntax-only', '-ivfsoverlay', $syntaxOverlay)
    for ($i = [Array]::IndexOf($recipe, '-std=gnu11'); $i -lt $recipe.Length; $i++) {
        if ($recipe[$i] -eq '-o') { $i++; continue }
        $arguments += $recipe[$i]
    }
    & $clang @arguments
    if ($LASTEXITCODE -ne 0) { throw "Clang check failed for $($recipe[-1])" }
    Write-Output "Clang syntax passed for $(Split-Path $recipe[-1] -Leaf)"
}

function Source-Slice([string]$path, [string]$first, [string]$next) {
    $source = Get-Content "$here/lane/runtime/$path" -Raw
    $begin = $source.IndexOf($first)
    if ($begin -lt 0) { throw "Fixture start missing: $first" }
    $end = $source.IndexOf($next, $begin)
    if ($end -lt 0) { throw "Fixture end missing: $next" }
    $source.Substring($begin, $end - $begin)
}
@(
    Source-Slice vk_exec_draw.c 'static int stage_named_pool_free(' '// ---- descriptors'
    Source-Slice vk_exec.c 'static uint32_t group_peek_named(' '// Ordinary state/draw stretches'
) | Set-Content "$here/extracted-groups.inc"

& $clang -std=c11 -O2 -Wall -Wextra -Werror "$here/check_groups.c" -o "$here/check_groups.exe"
if ($LASTEXITCODE -ne 0) { throw 'Replay eligibility fixture failed to compile' }
& "$here/check_groups.exe"
if ($LASTEXITCODE -ne 0) { throw 'Replay eligibility fixture failed' }
Write-Output 'Named-pool replay eligibility fixture passed'
