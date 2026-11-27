param(
    [string] $Capture = (Join-Path $PSScriptRoot '../resource-core-hybrid-player-clean-stack'),
    [ValidateSet('kokiri', 'field')][string] $Scene = 'kokiri'
)
$ErrorActionPreference = 'Stop'
function GzipRead([string] $path) {
    $inputFile = [IO.File]::OpenRead($path)
    $decoder = [IO.Compression.GZipStream]::new($inputFile, [IO.Compression.CompressionMode]::Decompress)
    $buffer = [IO.MemoryStream]::new()
    try { $decoder.CopyTo($buffer); return ,$buffer.ToArray() } finally { $decoder.Dispose(); $buffer.Dispose() }
}
$run = (Get-ChildItem (Join-Path $Capture 'gameplay') -Filter 'replay-points.txt.gz' -Recurse |
    Where-Object { $_.Directory.Name.StartsWith($Scene + '-') } | Select-Object -First 1).DirectoryName
$summary = [Text.Encoding]::UTF8.GetString((GzipRead (Join-Path $run 'clean-cadence-summary.json.gz'))) | ConvertFrom-Json -AsHashtable
$first = $summary.cadence.first_present
$last = $summary.cadence.last_present
$raw = GzipRead (Join-Path $run 'cadence.bin.gz')
$count = [BitConverter]::ToUInt32($raw, 8)
$stride = switch ([Text.Encoding]::ASCII.GetString($raw, 0, 7)) {
    'NX2CAD2' { 176 }
    'NX2CAD3' { 216 }; 'NX2CAD5' { 624 }
    default { throw 'Unknown cadence record' }
}
$start = $stop = 0
for ($i=0; $i -lt $count; $i++) {
    $offset = 24 + $i * $stride
    $id = [BitConverter]::ToUInt64($raw, $offset)
    $time = [BitConverter]::ToUInt64($raw, ($offset + 8))
    if ($id -eq $first) { $start = $time }
    if ($id -eq $last) { $stop = $time }
}
if ($start -le 0 -or $stop -le $start) { throw 'No matching frame boundaries' }
$points = [Text.Encoding]::UTF8.GetString((GzipRead (Join-Path $run 'replay-points.txt.gz')))
$imageBase = [Convert]::ToUInt64([regex]::Match($points, '(?m)^base ([a-f0-9]+)').Groups[1].Value, 16)
$linkBase = 0x140000000
$exe = Join-Path $Capture 'ocarina.exe'
$data = [IO.File]::OpenRead($exe)
$binary = [IO.BinaryReader]::new($data)
try {
    $data.Position = 60
    $pe = $binary.ReadUInt32()
    $data.Position = $pe + 48
    $linkBase = $binary.ReadUInt64()
} finally { $binary.Dispose() }
$nm = 'C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/nm.exe'
$symbols=[Collections.Generic.SortedList[uint64,string]]::new()
& $nm -n $exe | ForEach-Object {
    if ($_ -match '^([0-9A-Fa-f]{8,16}) [tT] (\S+)') {
        $address=[Convert]::ToUInt64($Matches[1],16)
        if ($address -ge 0x150000000 -and $address -lt 0x151000000) { $symbols[$address]=$Matches[2] }
    }
}
function symbol_at([uint64] $pc) {
    if($pc -lt $imageBase -or $pc -ge $imageBase + 536870912){ return '<external>' }
    [uint64]$address=$pc-$imageBase+$linkBase
    $lo=0; $hi=$symbols.Count
    while($lo -lt $hi) {
        $m=($lo+$hi) -shr 1
        if($symbols.Keys[$m] -le $address){$lo=$m+1}else{$hi=$m}
    }
    if($lo -le 0 -or $address -ge 0x151000000){return '<generated>'}
    return $symbols.Values[$lo-1]
}
$all=0; $scope=0; $exclude=0
$leaf=@{}; $stack=@{}; $direct=@{}; $binding=@{}
foreach($line in $points.Split([char]10)) {
    if(!$line.StartsWith('point ')){continue}
    $f=$line.Trim().Split(' ')
    [uint64] $t=$f[1]
    if($t -lt $start -or $t -ge $stop){continue}
    $all++
    $frames=[Collections.Generic.List[string]]::new()
    for($j=4;$j -lt $f.Count;$j++){ $frames.Add((symbol_at ([Convert]::ToUInt64($f[$j],16)))) }
    $k=$frames.IndexOf('prepare_draw_ex')
    if($k -lt 0){continue}
    $scope++
    if($frames.Contains('named_table_prepare') -or $frames.Contains('named_table_install')){ $exclude++;continue}
    $x=$frames[0]
    if($x -eq '<external>') { $names=$frames.FindAll({param($a) $a -ne '<external>'}); if($names.Count){$x+=" via "+$names[0]} }
    $leaf[$x]++
    if($k){$direct[$frames[$k-1]]++}
    $b=$frames.IndexOf('bind_resources')
    if($b -gt 0){$binding[$frames[$b-1]]++}
    $seen=[Collections.Generic.HashSet[string]]::new()
    for($j=0;$j -lt $k;$j++){ if($seen.Add($frames[$j])){$stack[$frames[$j]]++} }
}
"total=$all prep_scope=$scope named_excluded=$exclude"
foreach($key in 'direct','binding','leaf','stack') {
    $key
    (Get-Variable -Name $key -ValueOnly).GetEnumerator() | Sort-Object Value -Descending | Select-Object -First 25 | Format-Table -AutoSize
}
