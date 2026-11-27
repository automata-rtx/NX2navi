param([Parameter(Mandatory)][string] $Clang)
$ErrorActionPreference = 'Stop'
$source = Get-Content -Raw (Join-Path $PSScriptRoot 'lane/runtime/texture_table_draw.inc')
function Get-Code([string] $Start, [string] $End) {
    $first = $source.IndexOf($Start)
    if ($first -lt 0) { throw "Missing $Start" }
    $last = $source.IndexOf($End, $first + $Start.Length)
    if ($last -lt 0) { throw "Missing $End" }
    $source.Substring($first, $last - $first)
}
$impl = @(
    (Get-Code 'static int named_table_prefix_forward(' 'typedef struct {')
    (Get-Code 'static int named_table_continuation_scope(' '// Planning serializes')
)
$fixture = Get-Content -Raw (Join-Path $PSScriptRoot 'check_continuation.c')
$file = Join-Path $PSScriptRoot 'check_continuation_generated.c'
$fixture.Replace('/* RUNTIME IMPLEMENTATION */', ($impl -join "`n")) | Set-Content -Encoding utf8 $file
$exe = Join-Path $PSScriptRoot 'check_continuation.exe'
$env:PATH = (Split-Path $Clang) + ';' + $env:PATH
& $Clang -std=gnu11 -O2 -Wall -Wextra -Werror $file -o $exe
if ($LASTEXITCODE) { throw "Continuation fixture compiler returned $LASTEXITCODE" }
& $exe
if ($LASTEXITCODE) { throw "Continuation fixture returned $LASTEXITCODE" }
