param(
    [string] $Build = (Join-Path $PSScriptRoot '..'),
    [string] $Out = $PSScriptRoot
)
$ErrorActionPreference = 'Stop'
function HashText([string] $s) {
    [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($s)))
}
function ReadJson([string] $f) {
    Get-Content -Raw -LiteralPath $f | ConvertFrom-Json -AsHashtable -Depth 100
}
function ReadLog([string] $f) {
    if (Test-Path -LiteralPath "$f.gz") {
        $file = [IO.File]::OpenRead("$f.gz")
        $gzip = [IO.Compression.GZipStream]::new($file, [IO.Compression.CompressionMode]::Decompress)
        $reader = [IO.StreamReader]::new($gzip)
        try { return $reader.ReadToEnd() } finally { $reader.Dispose() }
    }
    if (Test-Path -LiteralPath $f) { return Get-Content -Raw -LiteralPath $f }
}
$Build = (Resolve-Path -LiteralPath $Build).Path
$ancestry = @{}
foreach ($f in (rg --files -uuu $Build -g 'verified-build.json')) {
    try { $v = ReadJson $f } catch { continue }
    $id = $v.sha256
    if (!$id) { $id = $v.exe_sha256 }
    if (!$id -or $ancestry.ContainsKey($id)) { continue }
    $ancestry[$id] = [pscustomobject]@{sha=$id; parent=$v.parent_exe_sha256; lane=$v.variant; receipt=$f}
}
$ancestry.Values | Export-Csv (Join-Path $Out 'ancestry.csv') -NoTypeInformation
$seen = [Collections.Generic.HashSet[string]]::new()
$rows = foreach ($f in (rg --files -uuu $Build -g 'run.json' | Where-Object {$_ -match '\\gameplay(?:-timing)?\\'})) {
    try { $r = ReadJson $f } catch { continue }
    if ($r.scene -notin 'kokiri','field' -or !$r.executable_sha256 -or ($r.exit_code -ne 0) -or !$r.world_loaded) { continue }
    $dir = Split-Path $f
    $log = ReadLog (Join-Path $dir 'game.log')
    if (!$log) { continue }
    $logId = HashText $log
    if (!$seen.Add($logId)) { continue }
    $save = ($r.input_save_sha256.GetEnumerator() | Sort-Object Key | ForEach-Object {"$($_.Key)=$($_.Value)"}) -join ' '
    $settings = ($r.settings.GetEnumerator() | Where-Object {$_.Key -notmatch '(_DIR|_LOG|_OUTPUT|_PATH|SHADER_CACHE)$'} |
        Sort-Object Key | ForEach-Object {"$($_.Key)=$($_.Value)"}) -join ' '
    $visual = ($r.settings.GetEnumerator() | Where-Object {$_.Key -match '^(AA|DLSS|DLAA|TAA|RENDER_SCALE|GAME_RES|WINDOW_SIZE|BACKGROUND_WINDOW|REPLAY_ASYNC|REPLAY_PIPE|FRAMEGEN|FPS_LIMIT|VK_PRESENT|REALTIME|UBO_SNAPSHOT)$'} |
        Sort-Object Key | ForEach-Object {"$($_.Key)=$($_.Value)"}) -join ' '
    $tag = [regex]::Match($log, "segment: 'movement-start' frames (\d+)-(\d+), world ([\d.]+) to ([\d.]+) s: (\d+) frames in ([\d.]+) s, mean ([\d.]+) ms")
    $mid = [regex]::Matches($log, 'perf: frame (\d+): interval avg ([\d.]+) ms max [\d.]+ ms \([\d.]+ fps\);[^\r\n]+?replay avg ([\d.]+) ms;[^\r\n]+?world ([\d.]+) s')
    $ft = [regex]::Match($log, 'frametime: exit: (\d+) frames in ([\d.]+) s, mean ([\d.]+) fps, 1% low ([\d.]+) fps, over 25 ms (\d+), 50 ms (\d+), 100 ms (\d+)')
    $slow = [regex]::Match($log, 'frametime:   over 25 ms by cause:.*?replay (\d+) \(([\d.]+) ms avg\)')
    $world = [regex]::Match($log, 'frame step: world clock starts at present (\d+), ([\d.]+) s after the guest started')
    $mark = [regex]::Match($log, 'input: script frame (\d+) at ([\d.]+) ms: movement-start')
    $origin = if ($world.Success) { [int]$world.Groups[1].Value } else { 0 }
    $variant = $f.Substring($Build.Length + 1).Split('\')[0]
    $ar = $ancestry[$r.executable_sha256]
    $lane = if ($ar) { $ar.lane } else { $variant }
    $parent = if ($ar) { $ar.parent } else { $null }
    $windows = ($mid | ForEach-Object {
        "$([int]$_.Groups[1].Value - $origin):$($_.Groups[4].Value):$($_.Groups[2].Value):$($_.Groups[3].Value)"
    }) -join ' '
    [pscustomobject]@{
        lane=$lane; receipt_lane=$variant; exe=$r.executable_sha256; parent=$parent; scene=$r.scene; started=$r.started
        verified=$r.verified_executable_unchanged; foreground=$r.test_desktop.launch_mode; requested=$r.world_seconds_requested
        route=$r.route_sha256; save=HashText $save; strict=HashText "$($r.route_sha256) $save $settings"; visual=HashText $visual
        visual_settings=$visual; settings=$settings; log_id=$logId; receipt=$f
        motion_start=$tag.Groups[3].Value; motion_end=$tag.Groups[4].Value; motion_frames=$tag.Groups[5].Value
        motion_wall=$tag.Groups[6].Value; motion_ms=$tag.Groups[7].Value
        motion_start_logged=$mark.Groups[2].Value; origin_present=$origin; world_from_guest_s=$world.Groups[2].Value
        all_frames=$ft.Groups[1].Value; all_seconds=$ft.Groups[2].Value; all_fps=$ft.Groups[3].Value; all_tail=$ft.Groups[4].Value
        replay_slow_count=$slow.Groups[1].Value; replay_slow_ms=$slow.Groups[2].Value; windows=$windows
        named_issued=[regex]::Matches($log, 'texture-table issued pool_id=').Count
        prefix_requests=[regex]::Matches($log, 'descriptor-prefix request scene=').Count
        pool_summaries=[regex]::Matches($log, 'texture pool sets: (\d+) switches').Count
    }
}
$rows | Sort-Object started | Export-Csv (Join-Path $Out 'routes.csv') -NoTypeInformation
$rows | Where-Object motion_ms | Group-Object scene, strict | Sort-Object Count -Descending | ForEach-Object {
    $group = $_.Group
    [pscustomobject]@{
        scene=$group[0].scene; strict=$group[0].strict; extent=$group[0].motion_start + '-' + $group[0].motion_end
        runs=$group.Count; builds=($group.exe | Sort-Object -Unique).Count; route=$group[0].route
        oldest=($group | Sort-Object started | Select-Object -First 1).started
        range_ms="$([Linq.Enumerable]::Min([double[]]$group.motion_ms))..$([Linq.Enumerable]::Max([double[]]$group.motion_ms))"
    }
} | Export-Csv (Join-Path $Out 'matched-settings.csv') -NoTypeInformation
Write-Output "$($rows.Count) unique successful gameplay logs, $($ancestry.Count) verified executable records, $(@($rows | Where-Object motion_ms).Count) movement segments."
