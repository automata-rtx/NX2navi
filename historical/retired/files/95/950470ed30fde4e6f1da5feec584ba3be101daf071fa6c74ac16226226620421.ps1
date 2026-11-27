param(
    [Parameter(Mandatory)][string]$Log,
    [long]$FromWorldUs = 5000000,
    [long]$ThroughWorldUs = 9000000,
    [ValidateRange(1,100000000)][int]$MinimumDraws = 32,
    [switch]$Startup
)
$ErrorActionPreference = 'Stop'
$parts = 'pipeline','target','descriptors','table','vertex','index','authority','owner','part',
    'descriptor_offset','table_offset','vertex_offset','index_offset','dynamic'
$decl = 'no_receipt','conditional','unbounded','opaque','gpa','image'
$coverageMetrics = 'candidates','selected','grouped_bytes','parents','large_parents','large_observed','parent_invalid',
    'unindexed','origin_incomplete','child_selected','child_invalid'
$drawMetrics = 'draws','shape','literal_equal','normalized_equal','generation','args_changed','guest_bindings_changed',
    'compared','complete','observed_equal','owner_or_patch','only_patch','declare_ns','replay_ns',
    'compatible_declare_ns','compatible_replay_ns'
$arrays = 'first','changed','unknown','empty','declaration'
$metadata = 'frame','world_us','final','level'
$rows = New-Object 'System.Collections.Generic.List[object]'
$source = [IO.File]::OpenRead((Resolve-Path -LiteralPath $Log).Path)
$stream = $source
if ($Log.EndsWith('.gz')) {
    $stream = [IO.Compression.GzipStream]::new($source, [IO.Compression.CompressionMode]::Decompress)
}
$reader = [IO.StreamReader]::new($stream)
try {
    while ($null -ne ($line = $reader.ReadLine())) {
        if (!$line.Contains('exec-span-v2 frame=')) { continue }
        $row = @{}
        foreach ($field in [regex]::Matches($line, '([a-z_]+)=(-?\d+[\d,]*|parent|child|coverage)\b')) {
            $name = $field.Groups[1].Value
            $value = $field.Groups[2].Value
            $row[$name] = if ($arrays -contains $name) { [long[]]$value.Split(',') }
                elseif ($name -eq 'level') { $value } else { [long]$value }
        }
        $expected = if ($row.level -eq 'coverage') { $coverageMetrics } else { $drawMetrics + $arrays }
        foreach ($field in $metadata + $expected) {
            if (!$row.ContainsKey($field)) { throw "Malformed row, missing $field" }
        }
        if ($row.level -ne 'coverage') {
            foreach ($key in $arrays) {
                $names = if ($key -eq 'declaration') { $decl } else { $parts }
                if ($row[$key].Count -ne $names.Count) { throw "Invalid $key column count" }
                for ($i = 0; $i -lt $names.Count; $i++) { $row["${key}_$($names[$i])"] = $row[$key][$i] }
            }
            $first = ($row.first | Measure-Object -Sum).Sum
            $authorityReasons = ($row.declaration | Measure-Object -Sum).Sum
            if ($first + $row.observed_equal -ne $row.complete -or $row.complete -gt $row.compared -or
                $row.compared -gt $row.shape -or $row.shape -gt $row.draws -or $row.literal_equal -gt $row.shape -or
                $row.only_patch -gt $row.owner_or_patch -or $row.owner_or_patch -gt $row.complete -or
                $authorityReasons -ne $row.unknown_authority) { throw 'Invalid closure partition' }
            for ($i = 0; $i -lt $parts.Count; $i++) {
                if ($row.changed[$i] + $row.unknown[$i] + $row.empty[$i] -gt $row.compared) {
                    throw "Invalid observation partition for $($parts[$i])"
                }
            }
        }
        $rows.Add([pscustomobject]$row)
    }
} finally { $reader.Dispose(); $stream.Dispose(); $source.Dispose() }
if (!$rows.Count) { throw 'No exec-span-v2 checkpoints found' }
$windows = @($rows | Group-Object -Property frame,world_us,final | ForEach-Object {
    $roles = @($_.Group.level | Sort-Object -Unique)
    if ($_.Count -ne 3 -or $roles.Count -ne 3) { throw "Incomplete checkpoint $($_.Name)" }
    $coverage = $_.Group | Where-Object level -EQ coverage
    [pscustomobject]@{frame=$coverage.frame;world_us=$coverage.world_us;final=$coverage.final;coverage=$coverage;
        parent=($_.Group|Where-Object level -EQ parent);child=($_.Group|Where-Object level -EQ child)}
} | Sort-Object frame,world_us,final)
$inside = @($windows | Where-Object {$_.world_us -ge $FromWorldUs -and $_.world_us -le $ThroughWorldUs})
function Delta($from, $to, $metrics) {
    $out = [ordered]@{}
    foreach ($key in $metrics) {
        $out[$key] = if ($from) { $to.$key - $from.$key } else { $to.$key }
        if ($out[$key] -lt 0) { throw "Non-monotonic $key" }
    }
    $out
}
if ($Startup) {
    $from = $null
    $through = if ($inside.Count) { $inside[-1] } else { $windows[-1] }
} else {
    if ($inside.Count -lt 2 -or $inside[0].frame -eq $inside[-1].frame) { throw 'Need two distinct contained checkpoints' }
    $from = $inside[0]
    $through = $inside[-1]
}
$coverage = Delta $from.coverage $through.coverage $coverageMetrics
if (!$coverage.large_parents) { throw 'Coverage rejected: zero large parent recordings' }
if ($coverage.large_parents -ne $coverage.large_observed) { throw 'Coverage rejected: missed large parent recordings' }
$expanded = $drawMetrics + @($arrays | ForEach-Object {
    $key = $_
    $(if ($key -eq 'declaration') { $decl } else { $parts }) | ForEach-Object { "${key}_$_" }
})
$parent = Delta $from.parent $through.parent $expanded
$child = Delta $from.child $through.child $expanded
if ($coverage.selected -lt $MinimumDraws -or 10 * $parent.draws -lt 9 * $coverage.selected) {
    throw 'Coverage rejected: captured fewer than 90% of selected parent draws or below requested sample size'
}
if ($coverage.child_selected -and 10 * $child.draws -lt 9 * $coverage.child_selected) {
    throw 'Coverage rejected: captured fewer than 90% of selected child draws with recorded provenance'
}
[pscustomobject]@{
    from_frame=$from.frame; through_frame=$through.frame
    from_world_us=$from.world_us; through_world_us=$through.world_us
    contained_checkpoints=$inside.Count
    coverage=$coverage; parent=$parent; child=$child
} | ConvertTo-Json -Depth 4
