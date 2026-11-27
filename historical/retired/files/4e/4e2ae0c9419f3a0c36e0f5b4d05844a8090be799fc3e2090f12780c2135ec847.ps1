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
    'NX2CAD3' { 216 }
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
$target = 'sampled_resource|vk_texture_sample_(query|prepare)_locked|vk_texture_by_id_locked|tex_info_full|vk_cpu_sample_prepare_locked|vk_texture_table_sample_locked|named_table_prepare|pool_catch_up|texture_publication_update_selected|named_table_base_capture_impl|fresh_deps_(add|remove)|texture_table_watch_set'
$ranges = [Collections.Generic.List[object]]::new()
$previous = $null
& $nm -n $exe | ForEach-Object {
    if ($_ -match '^([0-9A-Fa-f]{8,16}) [tT] (\S+)') {
        $address = [Convert]::ToUInt64($Matches[1], 16)
        $symbol = $Matches[2]
        if ($previous -and $address -gt $previous.first) {
            $previous.last = $address
            $ranges.Add($previous)
            $previous = $null
        }
        if ($symbol -match "^($target)$") { $previous = @{name=$symbol;first=$address;last=0;leaf=0;inclusive=0} }
    }
}
$samples = 0
foreach ($line in ($points -split "`n")) {
    if (!$line.StartsWith('point ')) { continue }
    $fields = $line.Trim() -split ' '
    [uint64]$timestamp = $fields[1]
    if ($timestamp -lt $start -or $timestamp -ge $stop) { continue }
    $samples++
    $inStack = [Collections.Generic.HashSet[string]]::new()
    for ($i=4; $i -lt $fields.Count; $i++) {
        $pc = [Convert]::ToUInt64($fields[$i], 16)
        if ($pc -lt $imageBase -or $pc -gt $imageBase + 2147483648L) { continue }
        $address = $pc - $imageBase + $linkBase
        foreach ($range in $ranges) {
            if ($address -lt $range.first -or $address -ge $range.last) { continue }
            if ($i -eq 4) { $range.leaf++ }
            if ($inStack.Add($range.name)) { $range.inclusive++ }
        }
    }
}
Write-Output "$samples scoped raw replay samples"
$ranges | ForEach-Object { [pscustomobject]@{symbol=$_.name;leaf=$_.leaf;inclusive=$_.inclusive} } | Sort-Object inclusive -Descending
