param(
    [Parameter(Mandatory)]
    [ValidateSet('Chain', 'ChainField', 'ProofKokiri', 'ControlKokiri', 'ProofField', 'ProofCensus', 'ControlCensus', 'Publish')]
    [string] $Phase
)

$ErrorActionPreference = 'Stop'
$buildRoot = Split-Path -Parent $PSScriptRoot
$worktree = Split-Path -Parent $buildRoot
$python = (Get-ItemProperty 'HKCU:/Software/Python/PythonCore/3.13/InstallPath').ExecutablePath
$checker = Join-Path $buildRoot 'resource-core-hybrid-combined-on-cadence/gameplay/check_basics.py'
$summary = Join-Path $buildRoot 'resource-core-hybrid-player-table-delta/summarize_full_kokiri.py'
$proofDir = $PSScriptRoot
$chainDir = Join-Path $buildRoot 'resource-core-hybrid-player-frame-chain'

function Invoke-CheckedPython([string[]] $Arguments) {
    & $python -B @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "Python returned exit code $LASTEXITCODE."
    }
}

function Read-BuildDigest([string] $Stage) {
    $receipt = Get-Content -LiteralPath (Join-Path $Stage 'verified-build.json') -Raw | ConvertFrom-Json
    if ($receipt.parent_exe_sha256 -ne 'f570764f978ea9c2f9b73d18c09ea05792a3e5e0a7c581e545ed81b2e29ff006') {
        throw 'The stage receipt does not name the matched f570 renderer as its parent.'
    }
    return $receipt.sha256
}

function Read-LatestPass([string] $Stage, [string] $Digest, [string] $Tag) {
    $runRoot = Join-Path $Stage 'gameplay/basics'
    foreach ($run in (Get-ChildItem -LiteralPath $runRoot -Directory | Sort-Object LastWriteTimeUtc -Descending)) {
        if ($run.Name -notmatch ('^' + [regex]::Escape($Tag) + '(-attempt-\d+)?$')) { continue }
        $basicPath = Join-Path $run.FullName 'basics.json'
        if (-not (Test-Path -LiteralPath $basicPath)) { continue }
        $basic = Get-Content -LiteralPath $basicPath -Raw | ConvertFrom-Json
        if ($basic.passed -and $basic.executable_sha256 -eq $Digest) { return $run.FullName }
    }
    throw "No passing receipt found for $Tag on $Digest."
}

if ($Phase -eq 'Publish') {
    $digest = Read-BuildDigest $proofDir
    $null = Read-LatestPass $proofDir $digest 'kokiri-foreground-table-delta-1-full-prefix-proof-1'
    $null = Read-LatestPass $proofDir $digest 'field-foreground-table-delta-1-prefix-proof-1'
    $publisher = Join-Path $worktree 'tools/publish_latest_build.py'
    Invoke-CheckedPython @($publisher, '--build', $proofDir, '--advance-frozen', $digest)
    Invoke-CheckedPython @($publisher, '--verify-only')
    return
}

if (Get-Process 'Bodycam-Win64-Shipping' -ErrorAction SilentlyContinue) {
    throw 'The foreground benchmark needs an unused desktop and GPU. Bodycam is still running.'
}

$scene = 'kokiri'
$stage = $proofDir
$tag = 'kokiri-foreground-table-delta-1-full'
$flags = @('--full-kokiri')
switch ($Phase) {
    'Chain' {
        $stage = $chainDir
        $tag += '-frame-chain'
        $flags += '--frame-chain'
    }
    'ChainField' {
        $stage = $chainDir
        $scene = 'field'
        $tag = 'field-foreground-table-delta-1-full-frame-chain'
        $flags = @('--full-field', '--frame-chain')
    }
    'ProofKokiri' {
        $tag += '-prefix-proof-1'
        $flags += @('--prefix-proof', '1')
    }
    'ControlKokiri' {
        $tag += '-prefix-proof-0'
        $flags += @('--prefix-proof', '0')
    }
    'ProofField' {
        $scene = 'field'
        $tag = 'field-foreground-table-delta-1-prefix-proof-1'
        $flags = @('--prefix-proof', '1')
    }
    { $_ -in 'ProofCensus', 'ControlCensus' } {
        $proofMode = if ($_ -eq 'ProofCensus') {'1'} else {'0'}
        $tag += "-prefix-index-1-attribution-prefix-proof-${proofMode}-reuse-census"
        $flags += @('--prefix-index', '1', '--prefix-proof', $proofMode, '--route-attribution', '--reuse-census')
    }
}
$digest = Read-BuildDigest $stage
Invoke-CheckedPython (@($checker, $stage, $digest, '--save', $scene, '--foreground', '--table-delta', '1') + $flags)
$runDirectory = Read-LatestPass $stage $digest $tag
if ($scene -eq 'kokiri') {
    Invoke-CheckedPython @($summary, $runDirectory)
}
if ($Phase -in 'Chain', 'ChainField') {
    $reporter = Join-Path $chainDir 'frame_chain_report.py'
    Invoke-CheckedPython @($reporter, (Join-Path $runDirectory 'frame-chain.bin'), '--log',
        (Join-Path $runDirectory 'game.log.gz'), '--out', (Join-Path $runDirectory 'frame-chain-report'))
}