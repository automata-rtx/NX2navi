$ErrorActionPreference = 'Stop'
$match = Split-Path $PSScriptRoot
$root = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
$source = Join-Path $PSScriptRoot 'source/runtime'
$out = Join-Path $PSScriptRoot 'compiled'
[void](New-Item -ItemType Directory -Path $out -Force)
$manifest = Get-Content -LiteralPath (Join-Path $root '.worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json') -Raw | ConvertFrom-Json
$command = $manifest.compile.'vk_exec.c'
$clang = $command[0]
$env:PATH = "$(Split-Path $clang);$env:PATH"
$env:TEMP = $env:TMP = $out
$exe = Join-Path $out 'named-schedule.exe'
& $clang -std=gnu11 -O2 -Wall -Wextra -Werror -fsanitize=undefined -fsanitize-trap=all `
    -I $source (Join-Path $PSScriptRoot 'test_named_schedule.c') -o $exe
if ($LASTEXITCODE -ne 0) { throw 'Named-schedule test failed to compile.' }
& $exe
if ($LASTEXITCODE -ne 0) { throw 'Named-schedule test failed.' }

$overlay = Get-Content -LiteralPath (Join-Path $match 'ordered-draw/objects/overlay.json') -Raw | ConvertFrom-Json
$original = $command[-1].Replace('\', '/')
$existing = @($overlay.roots | Where-Object { $_.name -eq $original })
if ($existing.Count -ne 1) { throw 'Expected one WIP25 replay source.' }
$existing[0].'external-contents' = (Join-Path $source 'vk_exec.c').Replace('\', '/')
$overlay.roots += [pscustomobject]@{
    type = 'file'
    name = $original.Replace('/vk_exec.c', '/vk_named_record_schedule.h')
    'external-contents' = (Join-Path $source 'vk_named_record_schedule.h').Replace('\', '/')
}
$overlayPath = Join-Path $out 'overlay.json'
Set-Content -LiteralPath $overlayPath -Encoding utf8 -Value ($overlay | ConvertTo-Json -Depth 20)
$flags = @()
for ($i = 1; $i -lt $command.Count; ++$i) {
    $flag = $command[$i]
    switch ($flag) {
        '-ivfsoverlay' {$flags += @($flag, $overlayPath); ++$i}
        '-c' {$flags += '-fsyntax-only'}
        '-MD' {}
        {$_ -in @('-MF', '-MT', '-o')} {++$i}
        default {$flags += $flag}
    }
}
& $clang @flags
if ($LASTEXITCODE -ne 0) { throw 'WIP25 overlay replay syntax check failed.' }
Write-Output 'WIP25 overlay replay syntax check passed.'
