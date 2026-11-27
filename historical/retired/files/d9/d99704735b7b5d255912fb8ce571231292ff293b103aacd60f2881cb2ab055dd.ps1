param(
    [Parameter(Mandatory = $true)] [string] $Stage,
    [switch] $PreflightOnly,
    [switch] $ScoreOnly,
    [switch] $RetryConfigAbort,
    [switch] $StreamTrace
)
$ErrorActionPreference = 'Stop'
if ($PreflightOnly -and $ScoreOnly) { throw 'Select preflight or scoring.' }
if ($StreamTrace -and $RetryConfigAbort) { throw 'The v2 trace has no prior authorized attempt to retry.' }
$python = (Get-ItemProperty 'HKCU:/Software/Python/PythonCore/3.13/InstallPath').ExecutablePath
$location = (Resolve-Path -LiteralPath $Stage).Path
$worktree = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$runner = Join-Path $worktree 'build/resource-core-hybrid-combined-on-cadence/gameplay'
$stock = '43768105e587c3eaab57a121fe4bc30ed71d1e97b6a5b184d839f0e37b4abc31'
$proof = Get-Content -LiteralPath (Join-Path $location 'verified-build.json') -Raw | ConvertFrom-Json
$hash = (Get-FileHash -LiteralPath (Join-Path $location 'ocarina.exe')).Hash.ToLowerInvariant()
if ($proof.parent_exe_sha256 -ne $stock -or $proof.sha256 -ne $hash) { throw 'Diagnostic executable lineage changed.' }
$closure = Get-Content -LiteralPath (Join-Path $location 'source-provenance.json') -Raw | ConvertFrom-Json
$instrumentation = @('nvn_api_cmd.c','nvn_exec_span_origins.inc','texture_indirect_arena.inc','vk_exec_draw.c',
                     'vk_exec_span_draw_capture.inc','vk_exec_span_trace.h','vk_exec_span_trace.inc','vk_exec.c')
if ($StreamTrace) { $instrumentation += 'vk_exec_span_stream.inc' }
if (Compare-Object ($closure.merged.PSObject.Properties.Name | Sort-Object) ($instrumentation | Sort-Object)) {
    throw 'The diagnostic contains an unexpected source change.'
}
if ($closure.parent -ne $stock) { throw 'Diagnostic source does not descend directly from the desktop baseline.' }
foreach ($file in $closure.merged.PSObject.Properties) {
    $actual = (Get-FileHash -LiteralPath (Join-Path $location ('inputs/runtime/' + $file.Name))).Hash.ToLowerInvariant()
    if ($actual -ne $file.Value) { throw "Staged source drift at $($file.Name)" }
}
if ($PreflightOnly) {
    & $python -B (Join-Path $runner 'preflight.py')
    exit $LASTEXITCODE
}
$run = Join-Path $location 'gameplay/basics/kokiri-foreground-exec-span'
if ($RetryConfigAbort -and -not $ScoreOnly) {
    $before = Get-Content -LiteralPath (Join-Path $run 'basics.json') -Raw | ConvertFrom-Json
    $end = Get-Content -LiteralPath (Join-Path $run 'correctness-lines.log') -Raw
    if ($before.exit_code -ne 70 -or $before.world_loaded -or $before.desktop.visible_hwnd -or
        -not $before.protected_state_unchanged -or
        $end -notmatch 'FATAL: cfg: NX2NAVI_ROUTE_CADENCE_GPU has no row in the settings table') {
        throw 'The previous attempt did not match the known pre-window configuration abort.'
    }
}
if ($RetryConfigAbort) { $run += '-attempt-2' }
if (-not $ScoreOnly) {
    if (Test-Path -LiteralPath $run) { throw 'One short diagnostic was already attempted. Use -ScoreOnly.' }
    & $python -B (Join-Path $runner 'check_basics.py') $location $hash --save kokiri --foreground --exec-span
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
if ($StreamTrace) {
    $stream = Join-Path $worktree 'build/resource-core-hybrid-executable-span-stream/read-span.ps1'
    $report = & $stream -Log (Join-Path $run 'game.log.gz') -FromWorldUs 5000000 -ThroughWorldUs 9000000
    $report | Set-Content -LiteralPath (Join-Path $run 'span-v2-coverage.json') -Encoding utf8
    & $python -B (Join-Path $PSScriptRoot 'offline/score_stream.py') $run
} else {
    & $python -B (Join-Path $PSScriptRoot 'offline/short_span.py') $run
}
exit $LASTEXITCODE
