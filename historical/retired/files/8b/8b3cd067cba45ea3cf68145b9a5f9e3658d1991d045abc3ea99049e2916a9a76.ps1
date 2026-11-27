param([Parameter(Mandatory)][string] $Clang)

$ErrorActionPreference = 'Stop'
$source = Get-Content -Raw (Join-Path $PSScriptRoot 'lane/runtime/texture_table_draw.inc')
function Get-Code([string] $Start, [string] $End) {
    $first = $source.IndexOf($Start)
    if ($first -lt 0) { throw "Cannot find $Start" }
    $last = $source.IndexOf($End, $first + $Start.Length)
    if ($last -lt 0) { throw "Cannot find $End" }
    $source.Substring($first, $last - $first)
}
$runtime = @(
    (Get-Code 'typedef struct {' 'static PlatMutex named_table_planning')
    (Get-Code 'static void named_table_base_release' 'static void named_table_projection_changed')
    (Get-Code 'static int named_table_prefix_forward' 'static NamedTableBase *named_table_base_capture(')
    (Get-Code 'static const NamedTableBaseCell *named_table_prefix_cell' 'static int named_table_resolve(')
)
$resolve = Get-Code 'static int named_table_resolve(' 'static int named_table_resolve_pending('
$source = Get-Content -Raw (Join-Path $PSScriptRoot 'lane/runtime/vk_exec_draw.c')
$runtime += Get-Code 'typedef struct ViewNode' '// Integer formats'
$runtimeRoot = Join-Path $PSScriptRoot '../resource-path-source-f570764f/runtime'
$fixture = Get-Content -Raw (Join-Path $PSScriptRoot 'check_prefix_proof.c')
$file = Join-Path $PSScriptRoot 'check_prefix_proof_generated.c'
$fixture.Replace('/* RUNTIME SOURCE */', ($runtime -join "`n")).Replace('/* RESOLVER SOURCE */', $resolve) |
    Set-Content -Encoding utf8 $file
$exe = Join-Path $PSScriptRoot 'check_prefix_proof.exe'
& $Clang -std=gnu11 -Wall -Wextra -Werror -I $runtimeRoot $file -o $exe
if ($LASTEXITCODE) { throw "Prefix proof compiler returned $LASTEXITCODE" }
& $exe
if ($LASTEXITCODE) { throw "Prefix proof test returned $LASTEXITCODE" }
