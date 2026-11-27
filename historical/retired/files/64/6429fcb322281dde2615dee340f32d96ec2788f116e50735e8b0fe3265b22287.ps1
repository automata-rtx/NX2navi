$ErrorActionPreference = 'Stop'
$taskRoot = 'E:\OOT Remake Recomp Project\build\resource-path-validation'
if (Get-Process | Where-Object { $_.ProcessName -match '^(ocarina|2NX2Navi|nx2navi)$' }) { throw 'Game still running' }
$directories = @(
 'next4-workflow\candidate',
 'next4-workflow\candidate\diagnostic',
 'next4-workflow\candidate\area-history',
 'next-counters-4\candidate\area-history',
 'next5-workflow\candidate\diagnostic',
 'next5-workflow\candidate\area-history',
 'next-counters-5\candidate\area-history'
)
$plan = @()
foreach ($relative in $directories) {
 $directory = Join-Path $taskRoot $relative
 $manifest = Get-Content -LiteralPath (Join-Path $directory 'manifest.json') -Raw | ConvertFrom-Json
 foreach ($filename in @('ocarina.exe','stage\ocarina.exe')) {
  $path = [System.IO.Path]::GetFullPath((Join-Path $directory $filename))
  if (-not (Test-Path -LiteralPath $path)) { continue }
  if (-not $path.StartsWith($taskRoot + '\', [System.StringComparison]::OrdinalIgnoreCase)) { throw 'Path escaped private validation directory' }
  $node = Get-Item -LiteralPath $path
  $bytes = $node.Length
  while ($node.FullName -ne $taskRoot) {
   if ($node.Attributes -band [System.IO.FileAttributes]::ReparsePoint) { throw "Refusing reparse point: $($node.FullName)" }
   $node = Get-Item -LiteralPath (Split-Path -Parent $node.FullName)
  }
  $sha = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
  if ($sha -ne $manifest.sha256) { throw "Manifest mismatch: $path" }
  $plan += [pscustomobject]@{path=$path;sha256=$sha;bytes=$bytes}
 }
}
# All exact paths and manifest identities are validated before any deletion. Never traverse stage junctions.
foreach ($entry in $plan) { Remove-Item -LiteralPath $entry.path -Force }
$result = [pscustomobject]@{removed=$plan;freed_bytes=($plan | Measure-Object bytes -Sum).Sum;retained='NEXT3 checkpoint binaries; NEXT5 production executable; source, build manifests and compact evidence. Shared data and shader links untouched.'}
$result | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $taskRoot 'next-analysis\next5-cleanup.json')
$result | Select-Object freed_bytes,retained
