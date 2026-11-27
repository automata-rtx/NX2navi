param(
    [ValidateSet('field', 'kokiri')]
    [string] $Scene = 'field',
    [switch] $ScoreOnly,
    [switch] $Observe
)
$ErrorActionPreference = 'Stop'
$python = (Get-ItemProperty 'HKCU:/Software/Python/PythonCore/3.13/InstallPath').ExecutablePath
$stage = (Resolve-Path -LiteralPath $PSScriptRoot).Path
$worktree = Split-Path (Split-Path $stage -Parent) -Parent
$checker = Join-Path $worktree 'build/resource-core-hybrid-combined-on-cadence/gameplay/check_basics.py'
$receipt = Get-Content -LiteralPath (Join-Path $stage 'verified-build.json') -Raw | ConvertFrom-Json
$exe = Join-Path $stage 'ocarina.exe'
$hash = (Get-FileHash -LiteralPath $exe).Hash.ToLowerInvariant()
if ($hash -ne $receipt.sha256 -or $receipt.parent_exe_sha256 -ne '3ed426a666b341373cdf36f717946c5d89a7202e587b97a8c7a37d00c68c7275') {
    throw 'Precision build hash or published lineage differs from the route contract'
}
$run = Join-Path $stage "gameplay/basics/$Scene-foreground-table-delta-1-full-cadence-clean-stack"
if (-not $ScoreOnly) {
    if (Test-Path -LiteralPath $run) { throw 'The route already has an attempt. Use -ScoreOnly for a completed capture.' }
    Push-Location -LiteralPath $worktree
    try {
        $options = @('--save', $Scene, '--foreground', "--full-$Scene", '--table-delta', '1',
                     '--cadence', '--clean-stack', '--cadence-visual')
        if ($Observe) { $options += '--heap-observe' }
        & $python -B $checker $stage $hash @options
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally { Pop-Location }
}
& $python -B (Join-Path $stage 'offline/score_bundle.py') $run --exe $exe
exit $LASTEXITCODE
