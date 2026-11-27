$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$baseline = (Resolve-Path "$here/../resource-core-hybrid-player-partial-prefix").Path
$manifest = Get-Content "$baseline/input-manifest.json" -Raw | ConvertFrom-Json
$overlay = Get-Content "$baseline/overlay.json" -Raw | ConvertFrom-Json
foreach ($file in 'vk_exec_draw.c', 'vk_cpu_sample_source.inc') {
    $entry = @($overlay.roots | Where-Object name -Like "*/runtime/$file")
    if ($entry.Count -ne 1) { throw "Missing pinned source $file" }
    $entry[0].'external-contents' = "$here/lane/runtime/$file" -replace '\\', '/'
}
$fileOverlay = "$here/syntax-overlay.json"
$overlay | ConvertTo-Json -Depth 8 | Set-Content $fileOverlay
$command = $manifest.compile.'vk_exec_draw.c'
if (!$command) { throw 'Missing pinned compiler' }
$clang = $command[0]
$env:Path = "$(Split-Path $clang);$env:Path"
foreach ($file in 'vk_exec_draw.c', 'vk_texture.c') {
    $arguments = @('-fsyntax-only', '-ivfsoverlay', $fileOverlay)
    for ($i = [Array]::IndexOf($command, '-std=gnu11'); $i -lt $command.Length; $i++) {
        if ($command[$i] -eq '-o') { $i++; continue }
        $arguments += ($command[$i] -replace 'vk_exec_draw.c$', $file)
    }
    & $clang @arguments
    if ($LASTEXITCODE -ne 0) { throw "Pinned syntax check failed for $file" }
}

function Slice([string]$text, [string]$first, [string]$next) {
    $a = $text.IndexOf($first)
    if ($a -lt 0) { throw "Fixture missing $first" }
    $b = $text.IndexOf($next, $a)
    if ($b -lt 0) { throw "Fixture missing $next" }
    $text.Substring($a, $b - $a)
}
$draw = Get-Content "$here/lane/runtime/vk_exec_draw.c" -Raw
$sample = Get-Content "$here/lane/runtime/vk_cpu_sample_source.inc" -Raw
$texture = Get-Content "$baseline/inputs/runtime/vk_texture.c" -Raw
@(
    Slice $draw 'static int mixed_uniform_descriptor(' 'static VkDescriptorBufferInfo ubo_info_with_binding('
    Slice $texture 'static int source_permission_at(Tex *e, RcRegistryPosition position, RcRegistryReadObservation *out) {' 'static int source_permission_current('
    Slice $sample 'static int cpu_sample_read_permitted(' 'void vk_cpu_sample_release_locked('
    Slice $sample 'static int cpu_sample_resident_observe(' 'static int cpu_sample_prepare_slot_locked('
) | Set-Content "$here/under-test.inc"
$runtime = Split-Path (@($overlay.roots | Where-Object name -Like '*/runtime/vk_exec_draw.c')[0].name)
$includes = @($command | Where-Object { $_ -cmatch '^-I' })
& $clang -std=c11 -Wall -Wextra -Werror -O2 -ivfsoverlay $fileOverlay -I $runtime @includes "$here/check.c" -o "$here/check.exe"
if ($LASTEXITCODE -ne 0) { throw 'Exact binding fixture failed to compile' }
& "$here/check.exe"
if ($LASTEXITCODE -ne 0) { throw 'Exact binding fixture failed' }
'Pinned syntax and mixed recorded-input fixtures passed'
