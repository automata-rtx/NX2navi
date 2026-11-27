param(
    [ValidateSet('kokiri','field')] [string] $Scene = 'kokiri',
    [switch] $PreflightOnly,
    [switch] $ScoreOnly
)
$ErrorActionPreference = 'Stop'
if ($PreflightOnly -and $ScoreOnly) { throw 'Select preflight or scoring.' }
$root = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$build = Join-Path $root 'build/resource-core-hybrid-player-fourfold-production'
$runner = Join-Path $root 'build/resource-core-hybrid-combined-on-cadence/gameplay'
$frozen = Join-Path $root 'build/resource-core-hybrid-player-partial-prefix'
$python = (Get-ItemProperty 'HKCU:/Software/Python/PythonCore/3.13/InstallPath').ExecutablePath
$sha = '981111648e677e5a8c08e690f1569d8a63d92da94086e21cfb31e9b5d15c0df5'
$parent = '43768105e587c3eaab57a121fe4bc30ed71d1e97b6a5b184d839f0e37b4abc31'
$exe = Join-Path $build 'ocarina.exe'
$receipt = Get-Content -Raw -LiteralPath (Join-Path $build 'verified-build.json') | ConvertFrom-Json
$closure = Get-Content -Raw -LiteralPath (Join-Path $build 'source-provenance.json') | ConvertFrom-Json
if ($sha -ne (Get-FileHash -LiteralPath $exe).Hash.ToLowerInvariant() -or $sha -ne $receipt.sha256 -or
    $parent -ne $receipt.parent_exe_sha256 -or $parent -ne $closure.parent -or
    $closure.defaults.NX2NAVI_TEXTURE_NATIVE_COHORTS -ne '1' -or
    ($closure.merged.PSObject.Properties.Name | Where-Object { $_ -match '(exec_span|span_trace)' })) {
    throw 'The exact, instrumentation-free production source receipt differs.'
}
foreach ($file in $closure.merged.PSObject.Properties) {
    $actual = (Get-FileHash -LiteralPath (Join-Path $build ('inputs/runtime/' + $file.Name))).Hash.ToLowerInvariant()
    if ($actual -ne $file.Value) { throw "Staged source drift at $($file.Name)" }
}
if ($PreflightOnly) {
    & $python -B (Join-Path $runner 'preflight.py')
    exit $LASTEXITCODE
}
$run = Join-Path $build "gameplay/basics/$Scene-foreground-table-delta-1-full-cadence-clean-stack"
if (-not $ScoreOnly) {
    if (Test-Path -LiteralPath $run) { throw 'This route already has a protected attempt. Use -ScoreOnly.' }
    & $python -B (Join-Path $runner 'check_basics.py') $build $sha --save $Scene --foreground "--full-$Scene" `
        --table-delta 1 --cadence --clean-stack --cadence-visual --heap-observe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
$settings = (Get-Content -Raw -LiteralPath (Join-Path $run 'run.json') | ConvertFrom-Json).settings
if ($settings.TEXTURE_NATIVE_COHORTS -or $settings.EXEC_SPAN_TRACE -or $settings.TRACE) {
    throw 'Unexpected candidate switch or general trace.'
}
& $python -B (Join-Path $frozen 'offline/score_bundle.py') $run --exe $exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $python -B (Join-Path $PSScriptRoot 'offline/score_target.py') $build --scene $Scene
exit $LASTEXITCODE
