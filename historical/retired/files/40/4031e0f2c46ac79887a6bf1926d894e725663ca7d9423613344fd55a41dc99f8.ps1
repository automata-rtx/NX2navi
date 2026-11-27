$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$pinned = (Resolve-Path "$here/../resource-core-hybrid-player-fourfold-combined-frozen").Path
$overlay = Get-Content "$pinned/overlay.json" -Raw | ConvertFrom-Json
$source = @($overlay.roots | Where-Object name -Like '*/runtime/vk_exec.c')
if ($source.Count -ne 1) { throw 'Missing exact replay walker source' }
$base = [IO.File]::ReadAllText($source[0].'external-contents')
$changed = [IO.File]::ReadAllText("$here/lane/runtime/vk_exec.c")
$unguarded = 'const uint64_t perf_start = RW.n > 0 ? kern_now_ns() : 0;'
$guard = 'const int serial_perf = RW.n > 0 && (rt_trace & RT_TRACE_PERF);'
$site = 'const uint64_t perf_start = serial_perf ? kern_now_ns() : 0;'
$after = $changed.IndexOf($site)
if ($after -lt 0 -or $changed.IndexOf($guard) -lt 0 -or $changed.Contains($unguarded)) { throw 'Missing trace start gate' }
$close = $changed.IndexOf('if (serial_perf) {', $after)
$usage = $changed.IndexOf('RW.ser_ns[k] += kern_now_ns() - perf_start;', $close)
if ($usage -lt 0 -or $usage - $close -gt 250) { throw 'Missing trace stop gate' }
$restored = $changed.Remove($close, ('if (serial_perf) {').Length).Insert($close, 'if (RW.n > 0) {')
$first = $restored.IndexOf($guard)
$last = $restored.IndexOf($site, $first) + $site.Length
$restored = $restored.Remove($first,$last-$first).Insert($first,$unguarded)
if ($restored -cne $base) { throw 'Serial trace change alters unrelated source' }
$source[0].'external-contents' = "$here/lane/runtime/vk_exec.c" -replace '\\','/'
$out = "$here/check-overlay.json"
$overlay | ConvertTo-Json -Depth 8 | Set-Content $out
$manifest = Get-Content "$pinned/input-manifest.json" -Raw | ConvertFrom-Json
$command = $manifest.compile.'vk_exec.c'
if (!$command) { $command = $manifest.compile.'vk_exec_draw.c' }
$clang = $command[0]
$env:Path = "$(Split-Path $clang);$env:Path"
$arguments = @('-c', '-ivfsoverlay', $out)
for ($i = [Array]::IndexOf($command, '-std=gnu11'); $i -lt $command.Length; $i++) {
    if ($command[$i] -eq '-o') { $i++; continue }
    $arguments += ($command[$i] -replace 'vk_exec_draw\.c$', 'vk_exec.c')
}
& $clang @arguments -o "$here/vk_exec.o"
if ($LASTEXITCODE -ne 0) { throw 'Pinned replay walker compilation failed' }
Write-Output 'Only both serial replay timing calls and their report counters are gated. Pinned replay object compiled.'
