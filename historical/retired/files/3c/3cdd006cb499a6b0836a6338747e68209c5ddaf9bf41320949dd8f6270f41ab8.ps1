param([string]$Build,[string]$Audit,[switch]$RemoveCopies,[switch]$UseInventory)
$ErrorActionPreference = 'Stop'
$Build = (Resolve-Path -LiteralPath $Build).ProviderPath.TrimEnd([IO.Path]::DirectorySeparatorChar)
$Audit = (Resolve-Path -LiteralPath $Audit).ProviderPath
$prefix = $Build + [IO.Path]::DirectorySeparatorChar
$pathCompare = [StringComparison]::OrdinalIgnoreCase
if (!$Audit.StartsWith($prefix,$pathCompare)) { throw 'Audit directory is outside the build directory' }
Add-Type -TypeDefinition @"
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using Microsoft.Win32.SafeHandles;
public static class ExeCopyIdentity {
    [StructLayout(LayoutKind.Sequential)]
    public struct ByHandle {
        public uint a,ctimeLo,ctimeHi,atimeLo,atimeHi,wtimeLo,wtimeHi,vol,szHi,szLo,links,iHi,iLo;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct StandardInfo {
        public long allocated, size;
        public uint links;
        public byte deleting, directory;
    }
    [DllImport("kernel32.dll",SetLastError=true)]
    static extern bool GetFileInformationByHandle(SafeFileHandle h, out ByHandle i);
    [DllImport("kernel32.dll",SetLastError=true)]
    static extern bool GetFileInformationByHandleEx(SafeFileHandle h, int kind, out StandardInfo i, uint bytes);
    public sealed class Result {
        public string FileId,Hash;
        public uint Links;
        public long Allocated;
    }
    public static Result Probe(string path, bool hash) {
        using (var file=new FileStream(path,FileMode.Open,FileAccess.Read,FileShare.Read | FileShare.Delete,
                                      1024*1024,FileOptions.SequentialScan)) {
            ByHandle i;
            StandardInfo s;
            if(!GetFileInformationByHandle(file.SafeFileHandle,out i) ||
               !GetFileInformationByHandleEx(file.SafeFileHandle,1,out s,(uint)Marshal.SizeOf(typeof(StandardInfo))))
                throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error(),path);
            var result=new Result{FileId=String.Format("{0:x8}:{1:x8}{2:x8}",i.vol,i.iHi,i.iLo),
                                  Links=i.links,Allocated=s.allocated};
            if(hash) {
                using (var sha=SHA256.Create())
                    result.Hash=BitConverter.ToString(sha.ComputeHash(file)).Replace("-","").ToLowerInvariant();
            }
            return result;
        }
    }
}
"@
function Assert-SafeFile([string]$Path) {
    $f = Get-Item -LiteralPath $Path -Force
    if ($f.PSIsContainer -or $f.Name -ine 'ocarina.exe' -or !$f.FullName.StartsWith($prefix,$pathCompare) -or
        $f.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint)) { throw "Unexpected file path: $Path" }
    $relative = $f.FullName.Substring($prefix.Length)
    if ($relative -notmatch '^(combined|diagnostic)-next7-[^\\]+\\') { throw "Unexpected executable family: $Path" }
    $parent = $f.Directory
    while ($parent) {
        if ($parent.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint)) { throw "Redirected path: $($parent.FullName)" }
        if ($parent.FullName.Equals($Build,$pathCompare)) { return $f }
        if (!$parent.FullName.StartsWith($prefix,$pathCompare)) { break }
        $parent = $parent.Parent
    }
    throw "Path escaped intended directory: $Path"
}
function ActivePaths {
    $paths=@(Get-CimInstance Win32_Process -Filter "Name = 'ocarina.exe'" | ForEach-Object {
        if (!$_.ExecutablePath) { throw "Cannot verify executable of active process $($_.ProcessId)" }
        [IO.Path]::GetFullPath($_.ExecutablePath)
    })
    return $paths
}
$protected = Join-Path $Build 'combined-next7-native-sample/diagnostic-stage/ocarina.exe'
$active = @(ActivePaths)
$rows = if ($UseInventory) {
    @(Get-Content -LiteralPath (Join-Path $Audit 'inventory.json') -Raw | ConvertFrom-Json)
} else {
@(Get-ChildItem -LiteralPath $Build -Directory | Where-Object Name -match '^(combined|diagnostic)-next7-' |
          ForEach-Object { Get-ChildItem -LiteralPath $_.FullName -Filter ocarina.exe -File -Recurse } |
          Sort-Object FullName | ForEach-Object {
    $f = Assert-SafeFile $_.FullName
    $identity = [ExeCopyIdentity]::Probe($f.FullName,$true)
    $disposable = $f.Directory.Name -match '^(probe-stage|diagnostic-stage)($|-)'
    $canonical = if ($f.FullName -ieq $protected) { 0 } elseif ($f.Directory.Name -eq 'candidate' -and
                    $f.Directory.Parent.Parent.FullName -ieq $Build) { 1 } elseif (!$disposable) { 2 } else { 3 }
    [pscustomobject]@{
        path=$f.FullName; hash=$identity.Hash; bytes=$f.Length; allocated=$identity.Allocated; links=$identity.Links;
        physical_id=$identity.FileId; timestamp=$f.LastWriteTimeUtc.Ticks; disposable=[bool]$disposable;
        keep_priority=$canonical; active=$active -contains $f.FullName;
    }
})
}
$groups = @($rows | Group-Object hash)
$plan = @(foreach ($group in $groups) {
    $keep = $group.Group | Sort-Object keep_priority,path | Select-Object -First 1
    foreach ($file in $group.Group) {
        if ($file.disposable -and $file.keep_priority -ne 0 -and !$file.active -and $file.links -eq 1 -and
            $file.path -ine $keep.path -and $file.physical_id -ne $keep.physical_id -and $file.bytes -eq $keep.bytes) {
           [pscustomobject]@{
               path=$file.path; restore_source=$keep.path; sha256=$file.hash; bytes=$file.bytes;
               allocated=$file.allocated; file_id=$file.physical_id; timestamp=$file.timestamp;
           }
        }
    }
})
$report=[pscustomobject]@{
    build=$Build; scanned_paths=$rows.Count; distinct_sha256=$groups.Count;
    distinct_physical=@($rows | Group-Object physical_id).Count;
    retained_non_disposable=@($rows | Where-Object { !$_.disposable }).Count;
    retained_multilink=@($rows | Where-Object { $_.links -gt 1 }).Count;
    plan_paths=$plan.Count; plan_bytes=[long]($plan | Measure-Object -Property bytes -Sum).Sum;
    plan_allocated=[long]($plan | Measure-Object -Property allocated -Sum).Sum;
}
$rows | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $Audit 'inventory.json') -Encoding utf8
$plan | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $Audit 'restore-manifest.json') -Encoding utf8
$report | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $Audit 'summary.json') -Encoding utf8
$report | ConvertTo-Json -Depth 4
if (!$RemoveCopies) { return }
$journal = Join-Path $Audit 'removal-journal.jsonl'
foreach ($group in $plan | Group-Object restore_source) {
    $canonical = Assert-SafeFile $group.Name
    $verified = [ExeCopyIdentity]::Probe($canonical.FullName,$true)
    foreach ($file in $group.Group) {
        if ($verified.Hash -ne $file.sha256) { throw "Restore source changed: $($canonical.FullName)" }
        $target = Assert-SafeFile $file.path
        if ($target.Directory.Name -notmatch '^(probe-stage|diagnostic-stage)($|-)') { throw "Not a staged clone: $($file.path)" }
        $identity = [ExeCopyIdentity]::Probe($target.FullName,$true)
        if ($identity.Links -ne 1 -or $identity.FileId -ne $file.file_id -or $identity.FileId -eq $verified.FileId -or
            $target.Length -ne $file.bytes -or $target.LastWriteTimeUtc.Ticks -ne $file.timestamp -or
            $identity.Hash -ne $verified.Hash) {
            throw "Inventory changed: $($file.path)"
        }
        if (@(ActivePaths) -contains $target.FullName) {
            ([pscustomobject]@{status='skipped-active';path=$file.path} | ConvertTo-Json -Compress) |
                Add-Content -LiteralPath $journal -Encoding utf8
            continue
        }
        Remove-Item -LiteralPath $target.FullName -Force -ErrorAction Stop
        if (Test-Path -LiteralPath $target.FullName) { throw "Removal did not complete: $($target.FullName)" }
        ([pscustomobject]@{status='removed';path=$file.path;restore_source=$file.restore_source;
                           sha256=$file.sha256;bytes=$file.bytes;allocated=$file.allocated} | ConvertTo-Json -Compress) |
            Add-Content -LiteralPath $journal -Encoding utf8
    }
}
