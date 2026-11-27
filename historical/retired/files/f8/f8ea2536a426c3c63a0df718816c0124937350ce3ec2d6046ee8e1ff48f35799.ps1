param([Parameter(Mandatory)][string] $Clang)
$ErrorActionPreference = 'Stop'
$source = Get-Content -Raw (Join-Path $PSScriptRoot 'lane/runtime/vk_exec_draw.c')
function Get-Code([string] $Start, [string] $End) {
    $first = $source.IndexOf($Start)
    if ($first -lt 0) { throw "Missing $Start" }
    $last = $source.IndexOf($End, $first + $Start.Length)
    if ($last -lt 0) { throw "Missing $End" }
    $source.Substring($first, $last - $first)
}
$admission = @(
    (Get-Code 'static int sampler_set_eligible(' '#include "texture_table_draw.inc"')
    (Get-Code 'static int sampler_sets_available(' 'static void sampler_descriptor_pressure_update(')
)
$source = Get-Content -Raw (Join-Path $PSScriptRoot 'lane/runtime/texture_table_draw.inc')
$sparse = Get-Code 'static uint32_t named_table_prefix_keep_installed(' '// Planning serializes'
$fixture = Get-Content -Raw (Join-Path $PSScriptRoot 'check_spares.c')
$file = Join-Path $PSScriptRoot 'check_spares_generated.c'
$fixture.Replace('/* ADMISSION */', ($admission -join "`n")).Replace('/* CONTINUATION */', $sparse) |
    Set-Content -Encoding utf8 $file
$exe = Join-Path $PSScriptRoot 'check_spares.exe'
$env:PATH = (Split-Path $Clang) + ';' + $env:PATH
& $Clang -std=gnu11 -Wall -Wextra -Werror $file -o $exe
if ($LASTEXITCODE) { throw "Spare admission fixture compiler returned $LASTEXITCODE" }
& $exe
if ($LASTEXITCODE) { throw "Spare admission fixture returned $LASTEXITCODE" }
