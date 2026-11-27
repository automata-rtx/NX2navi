param(
    [Parameter(Mandatory)][string]$Log,
    [long]$FromWorldUs = 5000000,
    [long]$ThroughWorldUs = 9000000,
    [switch]$SchemaOnly
)
$ErrorActionPreference = 'Stop'
$keys = 'pipeline','target','descriptors','table','vertex','index','authority','owner','offset','dynamic','missing'
$metadata = 'frame','level','world_us','final'
$metrics = 'draws','shape','content_checked','content','generation','compared','observed_equal',
    'owner_or_patch','only_patch','dynamic_changes','offset_changes','declare_ns','replay_ns',
    'compatible_declare_ns','compatible_replay_ns','candidates','grouped_bytes','origin_unknown','parent_missing'
$rows = New-Object 'System.Collections.Generic.List[object]'
$fs = [IO.File]::OpenRead((Resolve-Path -LiteralPath $Log).Path)
$stream = $fs
if ($Log.EndsWith('.gz')) {
    $stream = [IO.Compression.GzipStream]::new($fs, [IO.Compression.CompressionMode]::Decompress)
}
$reader = [IO.StreamReader]::new($stream)
try {
    while ($null -ne ($line = $reader.ReadLine())) {
        if (!$line.Contains('exec-span frame=')) { continue }
        $row = @{}
        foreach ($field in [regex]::Matches($line, '([a-z_]+)=(-?\d+|parent|child)\b')) {
            $name = $field.Groups[1].Value
            $value = $field.Groups[2].Value
            $row[$name] = if ($name -eq 'level') { $value } else { [long]$value }
        }
        foreach ($field in $metadata + $metrics) {
            if (!$row.ContainsKey($field)) { throw "Malformed row, missing $field" }
        }
        $differences = [regex]::Match($line, 'first_diff\([^\)]+\)=([0-9,]+)').Groups[1].Value.Split(',')
        if ($differences.Count -ne $keys.Count) { throw "Expected $($keys.Count) first-difference counters" }
        $partition = $row.observed_equal
        for ($i = 0; $i -lt $keys.Count; $i++) {
            $row['first_' + $keys[$i]] = [long]$differences[$i]
            $partition += [long]$differences[$i]
        }
        if ($partition -ne $row.compared -or $row.content -gt $row.content_checked -or
            $row.content_checked -gt $row.shape -or $row.compared -gt $row.shape -or
            $row.owner_or_patch -gt $row.compared -or $row.only_patch -gt $row.owner_or_patch) {
            throw 'Invalid cumulative observations'
        }
        $rows.Add([pscustomobject]$row)
    }
} finally { $reader.Dispose(); $stream.Dispose(); $fs.Dispose() }
if (!$rows.Count) { throw 'No exec-span checkpoints found' }
$windows = @($rows | Group-Object -Property frame,world_us,final | ForEach-Object {
    if ($_.Count -ne 2 -or !($_.Group.level -contains 'parent') -or !($_.Group.level -contains 'child')) {
        throw "Missing paired parent/child rows for $($_.Name)"
    }
    $parent = $_.Group | Where-Object level -EQ parent
    $child = $_.Group | Where-Object level -EQ child
    [pscustomobject]@{frame=$parent.frame;world_us=$parent.world_us;final=$parent.final;parent=$parent;child=$child}
} | Sort-Object frame,world_us,final)
if ($SchemaOnly) {
    [pscustomobject]@{pair_count=$windows.Count;last=$windows[-1]} | ConvertTo-Json -Depth 5
    exit
}
$inside = @($windows | Where-Object {$_.world_us -ge $FromWorldUs -and $_.world_us -le $ThroughWorldUs})
if ($inside.Count -lt 2) { throw 'Need two complete checkpoints inside the protected guest route window' }
$first, $last = $inside[0], $inside[-1]
if ($first.frame -eq $last.frame) { throw 'Protected route window contains only one gfx frame checkpoint' }
function Delta($from, $to) {
    $out = [ordered]@{}
    foreach ($field in $metrics + ($keys | ForEach-Object {'first_' + $_})) {
        $out[$field] = $to.$field - $from.$field
        if ($out[$field] -lt 0) { throw "Non-monotonic $field" }
    }
    $out
}
[pscustomobject]@{
    first_world_us=$first.world_us; last_world_us=$last.world_us
    first_frame=$first.frame; last_frame=$last.frame
    in_route_checkpoints=$inside.Count; total_checkpoints=$windows.Count
    final_checkpoint_seen=(@($windows | Where-Object final -EQ 1).Count -gt 0)
    parent=(Delta $first.parent $last.parent)
    child=(Delta $first.child $last.child)
} | ConvertTo-Json -Depth 5
