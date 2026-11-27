$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$baseline = (Resolve-Path "$here/../resource-core-hybrid-player-retained-heap-fixed").Path
$manifest = Get-Content "$baseline/input-manifest.json" -Raw | ConvertFrom-Json
$overlay = Get-Content "$baseline/overlay.json" -Raw | ConvertFrom-Json
$entry = @($overlay.roots | Where-Object name -Like '*/runtime/vk_exec_draw.c')
if ($entry.Count -ne 1) { throw 'Ambiguous pinned draw source' }
$source = "$here/lane/runtime/vk_exec_draw.c"
$entry[0].'external-contents' = $source -replace '\\', '/'
$fileOverlay = "$here/syntax-overlay.json"
$overlay | ConvertTo-Json -Depth 8 | Set-Content $fileOverlay
$recipe = $manifest.compile.'vk_exec_draw.c'
$clang = $recipe[0]
$env:Path = "$(Split-Path $clang);$env:Path"
$arguments = @('-fsyntax-only', '-ivfsoverlay', $fileOverlay)
for ($i = [Array]::IndexOf($recipe, '-std=gnu11'); $i -lt $recipe.Length; $i++) {
    if ($recipe[$i] -eq '-o') { $i++; continue }
    $arguments += $recipe[$i]
}
& $clang @arguments
if ($LASTEXITCODE -ne 0) { throw 'Pinned syntax check failed' }

function Extract([string]$text, [string]$first, [string]$next) {
    $start = $text.IndexOf($first)
    if ($start -lt 0) { throw "Missing fixture code: $first" }
    $end = $text.IndexOf($next, $start)
    if ($end -lt 0) { throw "Missing fixture code: $next" }
    $text.Substring($start, $end - $start)
}
$text = Get-Content $source -Raw
@(
    Extract $text 'static int sampler_set_allowed(' 'static void sampler_descriptor_pressure_update('
    Extract $text 'static int sampler_direct_admit(' 'static int indirect_spare_preflight('
) | Set-Content "$here/under-test.inc"
& $clang -std=c11 -O2 -Wall -Wextra -Werror "$here/check.c" -o "$here/check.exe"
if ($LASTEXITCODE -ne 0) { throw 'Direct bank admission fixture build failed' }
& "$here/check.exe"
if ($LASTEXITCODE -ne 0) { throw 'Direct bank admission fixture failed' }
'Direct bank pinned syntax and admission policy fixture passed'
